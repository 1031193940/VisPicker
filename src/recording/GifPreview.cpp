#include "recording/GifPreview.h"
#include "recording/FrameChange.h"
#include "recording/RecordingFiles.h"
#include "gif/GifReader.h"
#include "gif/GifTrim.h"
#include "imaging/Clipboard.h"
#include "platform/Compat.h"
#include "platform/Console.h"
#include "platform/FileCommit.h"
#include "platform/Gdi.h"
#include "platform/ToolbarIcon.h"
#include "platform/Window.h"

#include <Windowsx.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <iomanip>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace vispick {
namespace {
using PreviewClock = std::chrono::steady_clock;
constexpr UINT WorkerUpdated = WM_APP + 1;
constexpr UINT_PTR PlaybackTimer = 1;
enum class PreviewAction { None, Copy, TrimStart, TrimEnd, ResetTrim, PrevFrame, PlayPause, NextFrame, Save, Discard };
enum class TrimHandle { None, Start, End };

struct FrameTiming {
    std::int64_t begin = 0;
    std::int64_t end = 0;
    unsigned frameIndex = 0;
};

struct TimelineEntry {
    std::int64_t end;
    unsigned restartFrame;
};

class PreparedGifCopy final {
public:
    PreparedGifCopy(const std::filesystem::path& source, const std::optional<gif::GifTrimRange>& range,
                    const std::function<bool()>& cancelled, bool dither)
        : data_(StageFile(source, file_.path, range, cancelled, dither)) {}

    [[nodiscard]] GifClipboardFormats Publish(HWND owner) {
        const auto formats = data_.Publish(owner);
        file_.keep = formats.fileDrop;
        // Clipboard publication has completed. Previous file drops may now be
        // pruned when old, while startup leaves the current paste source alone.
        try {
            recording::CleanOldFiles(file_.path.parent_path(),
                                     std::filesystem::file_time_type::clock::now() - std::chrono::hours(24),
                                     recording::TemporaryGifKind::Clipboard, file_.path);
        } catch (...) { /* Best-effort cleanup must not change the copy result. */
        }
        return formats;
    }

private:
    static const std::filesystem::path& StageFile(const std::filesystem::path& source,
                                                  const std::filesystem::path& destination,
                                                  const std::optional<gif::GifTrimRange>& range,
                                                  const std::function<bool()>& cancelled, bool dither) {
        if (range) {
            gif::TrimRecordedGif(source, destination, *range, cancelled, dither);
        } else {
            std::filesystem::copy_file(ExtendedFilePath(source), ExtendedFilePath(destination),
                                       std::filesystem::copy_options::overwrite_existing);
        }
        return destination;
    }

    recording::TemporaryGif file_{recording::TemporaryGifKind::Clipboard};
    GifClipboardData data_;
};

bool RemoveFileQuietly(const std::filesystem::path& path) noexcept {
    if (path.empty()) { return false; }
    std::error_code ignored;
    try {
        return std::filesystem::remove(ExtendedFilePath(path), ignored);
    } catch (...) { return std::filesystem::remove(path, ignored); }
}

std::wstring FormatTime(std::int64_t milliseconds) {
    const auto seconds = milliseconds / 1000;
    const auto minuteSeconds = seconds % 60;
    return std::to_wstring(seconds / 60) + (minuteSeconds < 10 ? L":0" : L":") + std::to_wstring(minuteSeconds) + L"." +
           std::to_wstring(milliseconds / 100 % 10);
}
} // namespace

struct GifPreview::Implementation final : Window {
    RecordingResult result;
    HWND owner;
    UINT closedMessage;
    GifSavePathCallback chooseSavePath;
    bool english;
    // The worker owns WIC and GIF composition. One prefetched frame is shared
    // with the UI, which draws only its own displayed buffer.
    std::thread worker;
    std::mutex workerMutex;
    std::condition_variable workerChanged;
    bool stopWorker = false;
    std::optional<FrameTiming> prefetchedTiming;
    std::vector<std::uint32_t> prefetchedPixels;
    std::optional<std::int64_t> seekRequest;
    std::optional<unsigned> seekFrameRequest;
    std::optional<std::filesystem::path> saveDestination;
    std::optional<gif::GifTrimRange> outputTrim;
    bool copyRequested = false;
    std::unique_ptr<PreparedGifCopy> preparedCopy;
    std::exception_ptr copyFailure;
    bool saveComplete = false;
    bool originalCommitted = false;
    std::exception_ptr saveFailure;
    std::exception_ptr playbackFailure;
    std::vector<std::uint32_t> displayedPixels;
    FrameTiming displayedTiming;
    std::int64_t duration = 0;
    std::int64_t trimBegin = 0;
    std::int64_t trimEnd = 0;
    std::int64_t position = 0;
    PreviewClock::time_point playbackAnchor;
    std::optional<std::int64_t> pendingSeek;
    std::optional<unsigned> pendingFrameSeek;
    std::optional<std::int64_t> scrubPosition;
    TrimHandle activeTrimHandle = TrimHandle::None;
    TrimHandle hoveredTrimHandle = TrimHandle::None;
    LONG trimDragStartX = 0;
    bool trimDragMoved = false;
    std::vector<std::int64_t> sharedFrameEnds;
    std::vector<std::int64_t> uiFrameEnds;
    bool resumeAfterScrub = false;
    bool paused = false;
    bool modal = false;
    bool saving = false;
    bool copying = false;
    bool resumeAfterOutput = false;
    bool playbackUnavailable = false;
    bool closed = false;
    bool ownsTemporary = true;
    int dpi = 96;
    UniqueGdiObject<HFONT> interfaceFont;
    UniqueGdiObject<HPEN> iconPen;
    PreviewAction hoveredAction = PreviewAction::None;
    PreviewAction pressedAction = PreviewAction::None;
    std::optional<DibSection> paintBuffer;
    std::wstring durationText;
    std::wstring sizeText;
    std::wstring information;
    std::wstring outputStatus;
    bool sessionEnded = false;

    struct BusyScope {
        Implementation& preview;
        bool previous;
        explicit BusyScope(Implementation& value) : preview(value), previous(value.modal) { preview.modal = true; }
        ~BusyScope() {
            preview.modal = previous;
            PostMessageW(preview.owner, preview.closedMessage, 0, 0);
        }
        BusyScope(const BusyScope&) = delete;
        BusyScope& operator=(const BusyScope&) = delete;
    };

    Implementation(RecordingResult recording, const std::filesystem::path& temporary, HWND parent, UINT message,
                   GifSavePathCallback callback, bool englishLanguage)
        : result(std::move(recording)), owner(parent), closedMessage(message), chooseSavePath(std::move(callback)),
          english(englishLanguage) {
        result.path = temporary;
        if (result.path.empty() || result.cancelled || !result.error.empty() || !chooseSavePath || result.width <= 0 ||
            result.height <= 0 || result.frameCount == 0 || result.durationCentiseconds == 0 ||
            result.durationCentiseconds > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / 10) ||
            owner == nullptr || closedMessage < WM_APP || closedMessage > 0xBFFF) {
            throw std::invalid_argument("Invalid GIF preview result or callback");
        }
        duration = static_cast<std::int64_t>(result.durationCentiseconds * 10);
        trimEnd = duration;
        durationText = FormatTime(duration);
        std::wostringstream fileSize;
        fileSize << std::fixed << std::setprecision(1)
                 << static_cast<double>(std::filesystem::file_size(ExtendedFilePath(result.path))) / (1024.0 * 1024.0)
                 << L" MB";
        sizeText = fileSize.str();
        std::wostringstream description;
        description << result.width << L"×" << result.height << L" · " << std::fixed << std::setprecision(1)
                    << static_cast<double>(result.durationCentiseconds) / 100.0 << (english ? L" s · " : L" 秒 · ")
                    << result.frameCount << (english ? L" frames · " : L" 帧 · ") << sizeText;
        information = description.str();
    }
    ~Implementation() override {
        JoinWorker();
        Destroy(); // Before state read by the window procedure is destroyed.
        if (ownsTemporary) { static_cast<void>(RemoveFileQuietly(result.path)); }
    }

    [[nodiscard]] bool Busy() const noexcept { return modal || saving || copying; }
    [[nodiscard]] bool HasPendingSeek() const noexcept {
        return pendingSeek.has_value() || pendingFrameSeek.has_value();
    }

    void JoinWorker() noexcept {
        {
            const std::lock_guard lock(workerMutex);
            stopWorker = true;
        }
        workerChanged.notify_one();
        if (worker.joinable()) { worker.join(); }
    }

    void PrepareFrames(HWND window) noexcept {
        std::unique_ptr<gif::GifReader> reader;
        std::optional<gif::GifCanvas> canvas;
        std::vector<TimelineEntry> timeline;
        std::optional<std::int64_t> activeSeek;
        std::optional<unsigned> activeSeekFrame;
        unsigned nextFrame = 0;
        bool decodingDone = false;
        const auto interrupted = [&] {
            const std::lock_guard lock(workerMutex);
            return stopWorker || seekRequest || seekFrameRequest ||
                   ((activeSeek || activeSeekFrame) && (saveDestination || copyRequested));
        };
        for (;;) {
            std::optional<std::filesystem::path> destination;
            std::optional<gif::GifTrimRange> trim;
            bool copy = false;
            {
                std::unique_lock lock(workerMutex);
                workerChanged.wait(lock, [&] {
                    return stopWorker || saveDestination || copyRequested || seekRequest || seekFrameRequest ||
                           (!prefetchedTiming && (!decodingDone || activeSeek || activeSeekFrame));
                });
                // A committed UI save request finishes even during shutdown.
                if (stopWorker && !saveDestination) { return; }
                destination = std::exchange(saveDestination, std::nullopt);
                copy = std::exchange(copyRequested, false);
                if (destination || copy) { trim = std::exchange(outputTrim, std::nullopt); }
                if (seekFrameRequest) {
                    activeSeekFrame = std::exchange(seekFrameRequest, std::nullopt);
                    activeSeek.reset();
                } else if (seekRequest) {
                    activeSeek = std::exchange(seekRequest, std::nullopt);
                    activeSeekFrame.reset();
                }
            }
            if (destination) {
                reader.reset();               // WIC may hold a non-delete-sharing file handle.
                if (trim) { canvas.reset(); } // Reuse this memory for the export's composed canvas.
                std::exception_ptr failure;
                bool movedOriginal = false;
                try {
                    if (trim) {
                        std::error_code error;
                        if (std::filesystem::equivalent(ExtendedFilePath(result.path), ExtendedFilePath(*destination),
                                                        error)) {
                            throw std::invalid_argument(
                                "The output path must differ from the recording's temporary file");
                        }
                        recording::TemporaryGif staged(recording::TemporaryGifKind::Recording);
                        gif::TrimRecordedGif(result.path, staged.path, *trim, {}, result.dither);
                        recording::CommitFile(staged.path, *destination);
                    } else {
                        recording::CommitFile(result.path, *destination);
                        movedOriginal = true;
                    }
                } catch (...) { failure = std::current_exception(); }
                if (!failure) {
                    decodingDone = true;
                    activeSeek.reset();
                    activeSeekFrame.reset();
                }
                {
                    const std::lock_guard lock(workerMutex);
                    saveFailure = failure;
                    originalCommitted = movedOriginal;
                    saveComplete = true;
                }
            } else if (copy) {
                std::unique_ptr<PreparedGifCopy> prepared;
                std::exception_ptr failure;
                if (trim) {
                    reader.reset();
                    canvas.reset();
                }
                try {
                    prepared = std::make_unique<PreparedGifCopy>(
                        result.path, trim,
                        [this] {
                            const std::lock_guard lock(workerMutex);
                            return stopWorker;
                        },
                        result.dither);
                } catch (...) { failure = std::current_exception(); }
                const std::lock_guard lock(workerMutex);
                preparedCopy = std::move(prepared);
                copyFailure = failure;
            } else {
                try {
                    if (!reader) { reader = std::make_unique<gif::GifReader>(result.path); }
                    const auto& document = reader->Metadata();
                    if (document.width != static_cast<unsigned>(result.width) ||
                        document.height != static_cast<unsigned>(result.height) ||
                        document.frameCount != result.frameCount) {
                        throw std::runtime_error("Recorded GIF metadata does not match completion result");
                    }
                    const auto indexFrame = [&](const gif::GifFrameMetadata& frame) {
                        const auto begin = timeline.empty() ? 0 : timeline.back().end;
                        const auto delay = static_cast<std::int64_t>(frame.delayCentiseconds) * 10;
                        if (frame.delayCentiseconds < recording::MinimumFrameDelayCentiseconds ||
                            delay > duration - begin) {
                            throw std::runtime_error("Recorded GIF contains an invalid frame delay");
                        }
                        const auto frameIndex = static_cast<unsigned>(timeline.size());
                        const bool restart = frame.left == 0 && frame.top == 0 && frame.width == document.width &&
                                             frame.height == document.height && frame.transparentColorIndex < 0 &&
                                             frame.disposal != gif::DisposalMethod::Previous;
                        timeline.push_back(
                            {begin + delay, restart || timeline.empty() ? frameIndex : timeline.back().restartFrame});
                    };
                    unsigned targetFrame = nextFrame == document.frameCount ? 0 : nextFrame;
                    if (activeSeekFrame) {
                        targetFrame = std::min(*activeSeekFrame, document.frameCount - 1);
                        while (timeline.size() <= targetFrame) {
                            if (interrupted()) { break; }
                            indexFrame(reader->ReadFrameMetadata(static_cast<unsigned>(timeline.size())));
                        }
                        if (interrupted()) { continue; }
                    } else if (activeSeek) {
                        // Index the delays without decoding pixels. Partial and transparent frames
                        // still require composition from a known canvas or an opaque full frame.
                        const auto targetTime = std::min(*activeSeek, duration - 1);
                        while (timeline.size() < document.frameCount &&
                               (timeline.empty() || timeline.back().end <= targetTime)) {
                            if (interrupted()) { break; }
                            indexFrame(reader->ReadFrameMetadata(static_cast<unsigned>(timeline.size())));
                        }
                        if (interrupted()) { continue; }
                        const auto frame = std::upper_bound(
                            timeline.begin(), timeline.end(), targetTime,
                            [](std::int64_t time, const TimelineEntry& entry) { return time < entry.end; });
                        if (frame == timeline.end()) {
                            throw std::runtime_error("Recorded GIF duration does not match completion result");
                        }
                        targetFrame = static_cast<unsigned>(frame - timeline.begin());
                    }
                    const unsigned restartFrame =
                        targetFrame < timeline.size() ? timeline[targetFrame].restartFrame : 0;
                    if (!canvas || nextFrame > targetFrame + 1 || nextFrame < restartFrame ||
                        (!activeSeek && !activeSeekFrame && targetFrame == 0)) {
                        canvas.emplace(document);
                        nextFrame = restartFrame;
                    }
                    while (nextFrame <= targetFrame) {
                        if (interrupted()) { break; }
                        const auto frame = reader->ReadFrame(nextFrame);
                        if (nextFrame == timeline.size()) { indexFrame(frame.metadata); }
                        canvas->Compose(frame);
                        ++nextFrame;
                    }
                    if (interrupted()) { continue; }
                    const auto end = timeline.at(targetFrame).end;
                    if (targetFrame + 1 == document.frameCount && end != duration) {
                        throw std::runtime_error("Recorded GIF duration does not match completion result");
                    }
                    // With no published timing, the worker exclusively owns this buffer.
                    prefetchedPixels.assign(canvas->Pixels().begin(), canvas->Pixels().end());
                    if (timeline.size() < document.frameCount && targetFrame == 0 && !interrupted()) {
                        while (timeline.size() < document.frameCount) {
                            if (interrupted()) { break; }
                            indexFrame(reader->ReadFrameMetadata(static_cast<unsigned>(timeline.size())));
                        }
                    }
                    const std::lock_guard lock(workerMutex);
                    if (sharedFrameEnds.size() < timeline.size()) {
                        sharedFrameEnds.reserve(timeline.size());
                        for (std::size_t idx = sharedFrameEnds.size(); idx < timeline.size(); ++idx) {
                            sharedFrameEnds.push_back(timeline[idx].end);
                        }
                    }
                    if (stopWorker || seekRequest || seekFrameRequest ||
                        ((activeSeek || activeSeekFrame) && (saveDestination || copyRequested))) {
                        continue;
                    }
                    prefetchedTiming =
                        FrameTiming{targetFrame == 0 ? 0 : timeline[targetFrame - 1].end, end, targetFrame};
                    activeSeek.reset();
                    activeSeekFrame.reset();
                    decodingDone = document.frameCount == 1;
                } catch (...) {
                    reader.reset();
                    decodingDone = true;
                    activeSeek.reset();
                    activeSeekFrame.reset();
                    const std::lock_guard lock(workerMutex);
                    seekRequest.reset();
                    seekFrameRequest.reset();
                    playbackFailure = std::current_exception();
                }
            }
            PostMessageW(window, WorkerUpdated, 0, 0);
        }
    }

    int Scale(int logical) const noexcept { return MulDiv(logical, dpi, 96); }
    int FooterHeight() const noexcept { return Scale(100); }
    void UpdateDpi(UINT requested) {
        const auto version = GetWindowsVersion();
        const bool hasUiFont = version.major > 6 || (version.major == 6 && version.minor >= 2);
        const int targetDpi = static_cast<int>(requested);
        auto pen = CreateToolbarIconPen(targetDpi);
        const auto font =
            CreateFontW(-MulDiv(14, targetDpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                        english ? L"Segoe UI" : (hasUiFont ? L"Microsoft YaHei UI" : L"Microsoft YaHei"));
        if (!font) { throw std::runtime_error("Cannot create GIF preview font"); }
        interfaceFont.Reset(font);
        iconPen = std::move(pen);
        dpi = targetDpi;
    }
    SIZE OuterSize(int clientWidth, int clientHeight) const {
        const auto bounds =
            AdjustWindowBoundsForDpi({0, 0, clientWidth, clientHeight}, WS_OVERLAPPEDWINDOW, 0, static_cast<UINT>(dpi));
        return {bounds.right - bounds.left, bounds.bottom - bounds.top};
    }
    struct ActionButtons {
        RECT clipboard;
        RECT trimStart;
        RECT trimEnd;
        RECT resetTrim;
        RECT prevFrame;
        RECT playPause;
        RECT nextFrame;
        RECT save;
        RECT discard;
    };
    ActionButtons LayoutActions() const noexcept {
        RECT client{};
        GetClientRect(Handle(), &client);
        const LONG top = client.bottom - Scale(36);
        const LONG bottom = client.bottom - Scale(6);
        const LONG right = client.right - Scale(10);
        LONG prevLeft = Scale(184);
        LONG stepW = Scale(30);
        LONG playW = Scale(32);
        LONG playGap = Scale(4);
        LONG discardLeft = right - Scale(78);
        LONG saveRight = discardLeft - Scale(8);
        LONG saveLeft = saveRight - Scale(76);
        if (saveLeft < prevLeft + stepW * 2 + playW + playGap * 2 + Scale(6)) {
            prevLeft = Scale(178);
            stepW = Scale(24);
            playW = Scale(26);
            playGap = Scale(2);
            const LONG nextRight = prevLeft + stepW * 2 + playW + playGap * 2;
            const LONG available = std::max<LONG>(Scale(56), right - nextRight - Scale(8));
            const LONG buttonWidth = std::max<LONG>(Scale(26), (available - Scale(4)) / 2);
            discardLeft = right - buttonWidth;
            saveRight = discardLeft - Scale(4);
            saveLeft = saveRight - buttonWidth;
        }
        const RECT prevFrame{prevLeft, top, prevLeft + stepW, bottom};
        const RECT playPause{prevFrame.right + playGap, top, prevFrame.right + playGap + playW, bottom};
        const RECT nextFrame{playPause.right + playGap, top, playPause.right + playGap + stepW, bottom};
        return {{Scale(10), top, Scale(54), bottom},
                {Scale(62), top, Scale(94), bottom},
                {Scale(102), top, Scale(134), bottom},
                {Scale(142), top, Scale(174), bottom},
                prevFrame,
                playPause,
                nextFrame,
                {saveLeft, top, saveRight, bottom},
                {discardLeft, top, right, bottom}};
    }
    PreviewAction ActionAt(POINT point) const noexcept {
        const auto actions = LayoutActions();
        if (PtInRect(&actions.clipboard, point)) { return PreviewAction::Copy; }
        if (PtInRect(&actions.trimStart, point)) { return PreviewAction::TrimStart; }
        if (PtInRect(&actions.trimEnd, point)) { return PreviewAction::TrimEnd; }
        if (PtInRect(&actions.resetTrim, point)) { return PreviewAction::ResetTrim; }
        if (PtInRect(&actions.prevFrame, point)) { return PreviewAction::PrevFrame; }
        if (PtInRect(&actions.playPause, point)) { return PreviewAction::PlayPause; }
        if (PtInRect(&actions.nextFrame, point)) { return PreviewAction::NextFrame; }
        if (PtInRect(&actions.save, point)) { return PreviewAction::Save; }
        if (PtInRect(&actions.discard, point)) { return PreviewAction::Discard; }
        return PreviewAction::None;
    }
    void InvalidateFooter() noexcept {
        RECT footer{};
        GetClientRect(Handle(), &footer);
        footer.top = std::max(0L, footer.bottom - FooterHeight());
        InvalidateRect(Handle(), &footer, FALSE);
    }
    void SetHoveredAction(PreviewAction action) noexcept {
        if (hoveredAction == action) { return; }
        hoveredAction = action;
        InvalidateFooter();
    }
    void SetHoveredTrimHandle(TrimHandle handle) noexcept {
        if (hoveredTrimHandle == handle) { return; }
        hoveredTrimHandle = handle;
        InvalidateProgress();
    }
    void UpdateActionHover(POINT point) noexcept {
        const auto action = Busy() ? PreviewAction::None : ActionAt(point);
        const auto handle = (Busy() || action != PreviewAction::None) ? TrimHandle::None : TrimHandleAt(point);
        if ((action != PreviewAction::None || handle != TrimHandle::None) && hoveredAction == PreviewAction::None &&
            hoveredTrimHandle == TrimHandle::None) {
            TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, Handle(), 0};
            if (!TrackMouseEvent(&tracking)) { return; }
        }
        SetHoveredAction(action);
        SetHoveredTrimHandle(handle);
    }
    const wchar_t* ActionHint() const noexcept {
        if (activeTrimHandle == TrimHandle::Start || hoveredTrimHandle == TrimHandle::Start) {
            return english ? L"Drag to adjust start" : L"拖动调整起点";
        }
        if (activeTrimHandle == TrimHandle::End || hoveredTrimHandle == TrimHandle::End) {
            return english ? L"Drag to adjust end" : L"拖动调整终点";
        }
        switch (hoveredAction) {
        case PreviewAction::Copy:
            return english ? L"Copy GIF (Ctrl+C)" : L"复制 GIF (Ctrl+C)";
        case PreviewAction::TrimStart:
            return english ? L"Set start ([)" : L"设为起点 ([)";
        case PreviewAction::TrimEnd:
            return english ? L"Set end (])" : L"设为终点 (])";
        case PreviewAction::ResetTrim:
            return english ? L"Reset trim (Ctrl+R)" : L"重置裁剪 (Ctrl+R)";
        case PreviewAction::PrevFrame:
            return english ? L"Previous frame (←)" : L"上一帧 (←)";
        case PreviewAction::PlayPause:
            return paused ? (english ? L"Play (Space)" : L"播放 (空格)")
                          : (english ? L"Pause (Space)" : L"暂停 (空格)");
        case PreviewAction::NextFrame:
            return english ? L"Next frame (→)" : L"下一帧 (→)";
        case PreviewAction::Save:
            return english ? L"Save GIF (Ctrl+S)" : L"保存 GIF (Ctrl+S)";
        case PreviewAction::Discard:
            return english ? L"Discard (Esc)" : L"放弃 (Esc)";
        default:
            return nullptr;
        }
    }
    LONG TrackXForTime(std::int64_t time) const noexcept {
        const auto track = ProgressTrack();
        const auto width = std::max(1L, track.right - track.left - 1);
        const auto clamped = std::clamp<std::int64_t>(time, 0, duration);
        return track.left + static_cast<LONG>(static_cast<double>(clamped) / static_cast<double>(duration) * width);
    }
    TrimHandle TrimHandleAt(POINT point) const noexcept {
        if (playbackUnavailable || result.frameCount <= 1 || displayedPixels.empty()) { return TrimHandle::None; }
        const auto track = ProgressTrack();
        if (point.y < track.top || point.y >= track.bottom) { return TrimHandle::None; }
        const LONG tolerance = Scale(6);
        const LONG startX = TrackXForTime(trimBegin);
        const LONG endX = TrackXForTime(trimEnd);
        const LONG distStart = std::abs(point.x - startX);
        const LONG distEnd = std::abs(point.x - endX);
        if (distStart > tolerance && distEnd > tolerance) { return TrimHandle::None; }
        if (distStart < distEnd) { return TrimHandle::Start; }
        if (distEnd < distStart) { return TrimHandle::End; }
        return point.x >= endX ? TrimHandle::End : TrimHandle::Start;
    }
    std::int64_t SnapTrimBoundary(const TrimHandle handle, const std::int64_t rawMs) const noexcept {
        if (handle == TrimHandle::Start) {
            if (!uiFrameEnds.empty()) {
                std::int64_t best = 0;
                std::int64_t bestDist = std::abs(rawMs);
                for (std::size_t idx = 0; idx + 1 < uiFrameEnds.size(); ++idx) {
                    const std::int64_t candidate = uiFrameEnds[idx];
                    if (candidate >= trimEnd) { break; }
                    const std::int64_t dist = std::abs(rawMs - candidate);
                    if (dist < bestDist) {
                        bestDist = dist;
                        best = candidate;
                    }
                }
                return best;
            }
            const auto snapped = ((rawMs + 5) / 10) * 10;
            return std::clamp<std::int64_t>(snapped, 0, std::max<std::int64_t>(0, trimEnd - 20));
        }
        if (!uiFrameEnds.empty()) {
            std::int64_t best = duration;
            std::int64_t bestDist = std::abs(rawMs - duration);
            for (const std::int64_t candidate : uiFrameEnds) {
                if (candidate <= trimBegin) { continue; }
                const std::int64_t dist = std::abs(rawMs - candidate);
                if (dist < bestDist) {
                    bestDist = dist;
                    best = candidate;
                }
            }
            return best;
        }
        const auto snapped = ((rawMs + 5) / 10) * 10;
        return std::clamp<std::int64_t>(snapped, std::min<std::int64_t>(duration, trimBegin + 20), duration);
    }
    RECT ProgressArea() const noexcept {
        RECT client{};
        GetClientRect(Handle(), &client);
        return {Scale(12), client.bottom - FooterHeight() + Scale(4), client.right - Scale(12),
                client.bottom - FooterHeight() + Scale(30)};
    }
    RECT ProgressTrack() const noexcept {
        auto area = ProgressArea();
        area.left += Scale(4);
        area.right -= Scale(112);
        return area;
    }
    void InvalidateProgress() noexcept {
        auto area = ProgressArea();
        area.bottom += Scale(29);
        InvalidateRect(Handle(), &area, FALSE);
    }
    void Show() {
        if (Handle()) {
            ShowWindow(Handle(), SW_SHOWNORMAL);
            return;
        }
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor)) {
            throw std::runtime_error("Cannot locate GIF preview monitor");
        }
        UINT initialDpi = DpiForWindow(owner);
        for (const auto& display : EnumerateMonitors()) {
            if (EqualRect(&display.bounds, &monitor.rcMonitor)) {
                initialDpi = display.dpiX;
                break;
            }
        }
        UpdateDpi(initialDpi);
        const int availableWidth = (monitor.rcWork.right - monitor.rcWork.left) * 8 / 10;
        const int availableHeight = (monitor.rcWork.bottom - monitor.rcWork.top) * 8 / 10;
        const double scale =
            std::min({1.0, static_cast<double>(availableWidth) / result.width,
                      static_cast<double>(std::max(1, availableHeight - FooterHeight() - Scale(24))) / result.height});
        const int width = std::max(Scale(472), static_cast<int>(result.width * scale));
        const int height = std::max(Scale(180), static_cast<int>(result.height * scale) + FooterHeight());
        const auto outer = OuterSize(width, height);
        const LONG left = monitor.rcWork.left + (monitor.rcWork.right - monitor.rcWork.left - outer.cx) / 2;
        const LONG top = monitor.rcWork.top + (monitor.rcWork.bottom - monitor.rcWork.top - outer.cy) / 2;
        Create({L"VisPick.GifPreview", 0, IDC_ARROW}, english ? L"GIF Preview – VisPick" : L"GIF 预览 – VisPick",
               WS_OVERLAPPEDWINDOW, 0, {left, top, left + outer.cx, top + outer.cy}, WindowActivation::Interactive);
        // A normal unowned top-level window remains visible in the taskbar.
        worker = std::thread([this, window = Handle()] { PrepareFrames(window); });
        WakeWithin(50);
        ShowWindow(Handle(), SW_SHOWNORMAL);
        // A tray process may have been launched with STARTF_USESHOWWINDOW /
        // SW_HIDE. An explicitly requested preview must still become visible.
        if (!IsWindowVisible(Handle()) &&
            !SetWindowPos(Handle(), HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW)) {
            throw std::runtime_error("Cannot show GIF preview");
        }
    }
    void WakeWithin(UINT milliseconds) {
        if (!SetTimer(Handle(), PlaybackTimer, milliseconds, nullptr)) {
            throw std::runtime_error("Cannot schedule GIF playback");
        }
    }
    [[nodiscard]] std::int64_t PlaybackPosition(PreviewClock::time_point now) const noexcept {
        if (paused || HasPendingSeek() || displayedPixels.empty()) { return position; }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - playbackAnchor).count();
        return position + std::clamp<std::int64_t>(elapsed, 0, displayedTiming.end - position);
    }
    void Schedule() {
        if (closed || playbackUnavailable || scrubPosition || !Handle()) { return; }
        if (displayedPixels.empty() || HasPendingSeek()) {
            WakeWithin(50);
        } else if (!paused) {
            const auto untilFrame = displayedTiming.end - PlaybackPosition(PreviewClock::now());
            WakeWithin(untilFrame > 0 ? static_cast<UINT>(std::min<std::int64_t>(untilFrame, 100)) : 20U);
        }
    }
    void Advance() {
        if (modal || closed) { return; }
        KillTimer(Handle(), PlaybackTimer);
        if (saving) {
            std::exception_ptr failure;
            bool complete = false;
            bool movedOriginal = false;
            {
                const std::lock_guard lock(workerMutex);
                complete = std::exchange(saveComplete, false);
                if (complete) {
                    failure = std::exchange(saveFailure, {});
                    movedOriginal = originalCommitted;
                }
            }
            if (!complete) {
                WakeWithin(50);
                return;
            }
            saving = false;
            if (!failure) {
                ownsTemporary = !movedOriginal;
                Close();
                return;
            }
            try {
                std::rethrow_exception(failure);
            } catch (const std::exception& error) {
                outputStatus = (english ? L"Save failed. " : L"保存失败。") + ExceptionMessage(error);
            } catch (...) { outputStatus = english ? L"Could not save the recording." : L"无法保存录制。"; }
            if (resumeAfterOutput) { SetPaused(false); }
            InvalidateRect(Handle(), nullptr, FALSE);
            PostMessageW(owner, closedMessage, 0, 0);
            return;
        }
        if (copying) {
            CompleteCopy();
            return;
        }
        const auto now = PreviewClock::now();
        const bool first = displayedPixels.empty();
        bool loopWrapped = false;
        if (!first && !paused && !HasPendingSeek() && PlaybackPosition(now) >= trimEnd) {
            if (result.frameCount == 1) {
                position = trimBegin;
                playbackAnchor = now;
                InvalidateProgress();
                Schedule();
                return;
            }
            bool alreadyPrefetched = false;
            {
                const std::lock_guard lock(workerMutex);
                alreadyPrefetched = !playbackFailure && prefetchedTiming && prefetchedTiming->begin <= trimBegin &&
                                    trimBegin < prefetchedTiming->end;
            }
            if (!alreadyPrefetched) {
                RequestSeek(trimBegin);
                Schedule();
                return;
            }
            loopWrapped = true;
        }
        const bool frameDue =
            loopWrapped || (!paused && !HasPendingSeek() && PlaybackPosition(now) >= displayedTiming.end);
        bool presented = false;
        std::exception_ptr failure;
        {
            const std::lock_guard lock(workerMutex);
            if (uiFrameEnds.size() < sharedFrameEnds.size()) { uiFrameEnds = sharedFrameEnds; }
            failure = std::exchange(playbackFailure, {});
            if (!failure && !scrubPosition && prefetchedTiming && (first || HasPendingSeek() || frameDue)) {
                displayedPixels.swap(prefetchedPixels);
                if (first || HasPendingSeek() || loopWrapped) {
                    playbackAnchor = now;
                } else {
                    const auto stepped = playbackAnchor + std::chrono::milliseconds(displayedTiming.end - position);
                    const auto lag = now - stepped;
                    playbackAnchor =
                        (lag > std::chrono::milliseconds(200) || lag < std::chrono::milliseconds(-200)) ? now : stepped;
                }
                displayedTiming = *prefetchedTiming;
                position = pendingSeek.value_or(loopWrapped ? trimBegin : displayedTiming.begin);
                pendingSeek.reset();
                pendingFrameSeek.reset();
                prefetchedTiming.reset();
                presented = true;
            }
        }
        if (failure) {
            playbackUnavailable = true;
            pendingSeek.reset();
            pendingFrameSeek.reset();
            InvalidateRect(Handle(), nullptr, FALSE);
            std::rethrow_exception(failure);
        }
        if (presented) {
            workerChanged.notify_one();
            InvalidateRect(Handle(), nullptr, FALSE);
        } else if (!paused && !HasPendingSeek() && !scrubPosition) {
            InvalidateProgress();
        }
        Schedule();
    }
    void SetPaused(bool pause) {
        if (pause == paused || closed) { return; }
        const auto now = PreviewClock::now();
        if (pause) {
            position = PlaybackPosition(now);
            KillTimer(Handle(), PlaybackTimer);
        } else {
            playbackAnchor = now;
            if (!HasPendingSeek() && (position < trimBegin || position >= trimEnd)) {
                if (result.frameCount == 1 && !displayedPixels.empty()) {
                    position = trimBegin;
                } else {
                    RequestSeek(trimBegin);
                }
            }
        }
        paused = pause;
        if (!pause) { Schedule(); }
        InvalidateFooter();
    }
    [[nodiscard]] std::int64_t SeekPosition(LONG x) const noexcept {
        const auto track = ProgressTrack();
        const auto width = std::max(1L, track.right - track.left - 1);
        const auto offset = std::clamp(x - track.left, 0L, width);
        // Split the multiply so even a large valid duration fits in int64_t.
        return (duration / width) * offset + (duration % width) * offset / width;
    }
    void RequestSeek(std::int64_t target) {
        pendingSeek = target;
        pendingFrameSeek.reset();
        {
            const std::lock_guard lock(workerMutex);
            seekRequest = target;
            seekFrameRequest.reset();
            prefetchedTiming.reset();
        }
        workerChanged.notify_one();
    }
    void RequestFrameSeek(unsigned targetFrame) {
        pendingFrameSeek = targetFrame;
        pendingSeek.reset();
        {
            const std::lock_guard lock(workerMutex);
            seekFrameRequest = targetFrame;
            seekRequest.reset();
            prefetchedTiming.reset();
        }
        workerChanged.notify_one();
        Schedule();
        InvalidateProgress();
    }
    void StepFrame(std::int64_t delta) {
        if (Busy() || closed || playbackUnavailable || displayedPixels.empty()) { return; }
        FinishScrub(false);
        SetPaused(true);
        outputStatus.clear();
        const unsigned base = pendingFrameSeek.value_or(displayedTiming.frameIndex);
        const auto target = static_cast<unsigned>(std::clamp<std::int64_t>(
            static_cast<std::int64_t>(base) + delta, 0, static_cast<std::int64_t>(result.frameCount) - 1));
        if (!HasPendingSeek() && target == displayedTiming.frameIndex) {
            InvalidateProgress();
            return;
        }
        RequestFrameSeek(target);
    }
    [[nodiscard]] std::optional<gif::GifTrimRange> SelectedTrim() const noexcept {
        if (trimBegin == 0 && trimEnd == duration) { return std::nullopt; }
        return gif::GifTrimRange{static_cast<std::uint64_t>(trimBegin / 10), static_cast<std::uint64_t>(trimEnd / 10)};
    }
    void Trim(PreviewAction action) {
        if (Busy() || closed || scrubPosition || HasPendingSeek() || displayedPixels.empty() || playbackUnavailable) {
            return;
        }
        SetPaused(true);
        if (action == PreviewAction::TrimStart) {
            if (displayedTiming.begin >= trimEnd) {
                outputStatus = english ? L"The start frame must precede the end frame." : L"起始帧必须早于结束帧。";
                InvalidateProgress();
                return;
            }
            trimBegin = displayedTiming.begin;
        } else if (action == PreviewAction::TrimEnd) {
            if (displayedTiming.end <= trimBegin) {
                outputStatus = english ? L"The end frame must follow the start frame." : L"结束帧必须晚于起始帧。";
                InvalidateProgress();
                return;
            }
            trimEnd = displayedTiming.end;
        } else {
            trimBegin = 0;
            trimEnd = duration;
        }
        outputStatus.clear();
        InvalidateProgress();
    }
    void FinishScrub(bool seek) {
        if (!scrubPosition) { return; }
        const auto target = *std::exchange(scrubPosition, std::nullopt);
        if (GetCapture() == Handle()) { ReleaseCapture(); }
        if (seek && !playbackUnavailable) { RequestSeek(target); }
        if (resumeAfterScrub && (!seek || target != duration)) { SetPaused(false); }
        Schedule();
        InvalidateProgress();
    }
    void Close() {
        if (closed) { return; }
        closed = true;
        KillTimer(Handle(), PlaybackTimer);
        JoinWorker();
        Destroy();
        PostMessageW(owner, closedMessage, 0, 0);
    }
    void Discard(bool closePins = false) {
        if (Busy() || closed) { return; }
        SetHoveredAction(PreviewAction::None);
        FinishScrub(false);
        const bool resume = !paused;
        SetPaused(true);
        const BusyScope busy(*this);
        const auto question =
            closePins
                ? (english ? L"Discard this GIF recording, delete its temporary file, and close all pinned images?"
                           : L"放弃这段 GIF 录制、删除临时文件，并关闭所有参考图？")
                : (english ? L"Discard this GIF recording and delete its temporary file?"
                           : L"放弃这段 GIF 录制并删除临时文件？");
        const int answer = MessageBoxW(Handle(), question, L"VisPick", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
        if (sessionEnded || closed) { return; }
        if (answer == IDYES) {
            Close();
            // The decoder is closed. A locked file is cleaned on a later startup.
            if (RemoveFileQuietly(result.path)) { ownsTemporary = false; }
        } else if (resume) {
            SetPaused(false);
        }
    }
    void Save() {
        if (Busy() || closed) { return; }
        SetHoveredAction(PreviewAction::None);
        FinishScrub(false);
        const bool resume = !paused;
        SetPaused(true);
        const BusyScope busy(*this);
        std::optional<std::filesystem::path> destination;
        try {
            destination = chooseSavePath(Handle(), result.width, result.height);
        } catch (...) {
            if (!sessionEnded && !closed && resume) { SetPaused(false); }
            throw;
        }
        if (sessionEnded || closed) { return; }
        if (!destination) {
            if (resume) { SetPaused(false); }
            return;
        }
        WakeWithin(50); // Also recover if the worker's window message cannot be queued.
        outputStatus.clear();
        resumeAfterOutput = resume;
        saving = true;
        {
            const std::lock_guard lock(workerMutex);
            saveDestination = std::move(*destination);
            outputTrim = SelectedTrim();
        }
        workerChanged.notify_one();
        InvalidateRect(Handle(), nullptr, FALSE);
    }
    void Copy() {
        if (Busy() || closed) { return; }
        SetHoveredAction(PreviewAction::None);
        FinishScrub(false);
        resumeAfterOutput = !paused;
        SetPaused(true);
        WakeWithin(50);
        outputStatus.clear();
        copying = true;
        {
            const std::lock_guard lock(workerMutex);
            copyRequested = true;
            outputTrim = SelectedTrim();
        }
        workerChanged.notify_one();
        InvalidateProgress();
    }
    void CompleteCopy() {
        std::unique_ptr<PreparedGifCopy> prepared;
        std::exception_ptr failure;
        {
            const std::lock_guard lock(workerMutex);
            prepared = std::move(preparedCopy);
            failure = std::exchange(copyFailure, {});
        }
        if (!prepared && !failure) {
            WakeWithin(50);
            return;
        }
        try {
            if (failure) { std::rethrow_exception(failure); }
            static_cast<void>(prepared->Publish(Handle()));
            outputStatus = english ? L"Copied GIF to clipboard." : L"已复制 GIF 到剪贴板。";
        } catch (const std::exception& error) {
            outputStatus = (english ? L"Copy failed. " : L"复制失败。") + ExceptionMessage(error);
        } catch (...) { outputStatus = english ? L"Could not copy the recording." : L"无法复制录制。"; }
        copying = false;
        if (resumeAfterOutput) { SetPaused(false); }
        Schedule();
        InvalidateProgress();
        PostMessageW(owner, closedMessage, 0, 0);
    }
    void PaintProgress(HDC context) {
        const auto area = ProgressArea();
        const auto track = ProgressTrack();
        const auto shownPosition = scrubPosition.value_or(pendingSeek.value_or(PlaybackPosition(PreviewClock::now())));
        const auto width = std::max(1L, track.right - track.left - 1);
        const auto marker =
            track.left + static_cast<LONG>(static_cast<double>(shownPosition) / static_cast<double>(duration) * width);
        const LONG centerY = (track.top + track.bottom) / 2;
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        const RECT rail{track.left, centerY - Scale(2), track.right, centerY + Scale(2)};
        SetDCBrushColor(context, RGB(72, 76, 86));
        FillRect(context, &rail, brush);
        const RECT filled{rail.left, rail.top, marker, rail.bottom};
        SetDCBrushColor(context, RGB(99, 164, 255));
        FillRect(context, &filled, brush);
        const auto atTime = [&](std::int64_t time) {
            return track.left + static_cast<LONG>(static_cast<double>(time) / static_cast<double>(duration) * width);
        };
        const LONG start = atTime(trimBegin);
        const LONG end = atTime(trimEnd);
        if (SelectedTrim()) {
            SetDCBrushColor(context, RGB(46, 48, 55));
            const RECT excludedStart{rail.left, rail.top, start, rail.bottom};
            const RECT excludedEnd{end, rail.top, rail.right, rail.bottom};
            FillRect(context, &excludedStart, brush);
            FillRect(context, &excludedEnd, brush);
        }
        if (!playbackUnavailable && result.frameCount > 1) {
            const auto drawHandle = [&](const LONG x, const bool isStart, const bool emphasized) {
                SetDCBrushColor(context, emphasized       ? RGB(255, 206, 102)
                                         : SelectedTrim() ? RGB(255, 194, 86)
                                                          : RGB(180, 148, 84));
                const RECT bar{x - Scale(1), centerY - Scale(9), x + Scale(2), centerY + Scale(9)};
                FillRect(context, &bar, brush);
                const LONG earLeft = isStart ? x : x - Scale(4);
                const LONG earRight = isStart ? x + Scale(5) : x + Scale(1);
                const RECT topEar{earLeft, centerY - Scale(9), earRight, centerY - Scale(7)};
                const RECT bottomEar{earLeft, centerY + Scale(7), earRight, centerY + Scale(9)};
                FillRect(context, &topEar, brush);
                FillRect(context, &bottomEar, brush);
            };
            drawHandle(start, true, activeTrimHandle == TrimHandle::Start || hoveredTrimHandle == TrimHandle::Start);
            drawHandle(end, false, activeTrimHandle == TrimHandle::End || hoveredTrimHandle == TrimHandle::End);
        }
        if (!playbackUnavailable) {
            const RECT thumb{marker - Scale(3), centerY - Scale(7), marker + Scale(4), centerY + Scale(7)};
            SetDCBrushColor(context, RGB(226, 238, 255));
            FillRect(context, &thumb, brush);
        }
        RECT timeArea{track.right + Scale(8), area.top, area.right, area.bottom};
        const auto time = FormatTime(shownPosition) + L" / " + durationText;
        DrawTextW(context, time.c_str(), -1, &timeArea, DT_SINGLELINE | DT_RIGHT | DT_VCENTER | DT_NOPREFIX);
    }
    void DrawClient(HDC context, const RECT& client, const RECT& dirty) {
        SetDCBrushColor(context, RGB(28, 30, 35));
        const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        const auto fillBackground = [&](const RECT& bounds) {
            RECT clipped{};
            if (IntersectRect(&clipped, &dirty, &bounds)) { FillRect(context, &clipped, brush); }
        };
        const int imageHeight = std::max(1, static_cast<int>(client.bottom) - FooterHeight());
        RECT intersection{};
        if (displayedPixels.empty()) {
            fillBackground(client);
        } else {
            const double scale = std::min(static_cast<double>(std::max(1L, client.right)) / result.width,
                                          static_cast<double>(imageHeight) / result.height);
            const int shownWidth = std::max(1, static_cast<int>(result.width * scale));
            const int shownHeight = std::max(1, static_cast<int>(result.height * scale));
            const int left = (client.right - shownWidth) / 2;
            const int top = (imageHeight - shownHeight) / 2;
            const RECT frame{left, top, left + shownWidth, top + shownHeight};
            // Even in the low-memory drawing path, leave the previous image visible until its replacement is ready.
            fillBackground({0, 0, client.right, frame.top});
            fillBackground({0, frame.bottom, client.right, client.bottom});
            fillBackground({0, frame.top, frame.left, frame.bottom});
            fillBackground({frame.right, frame.top, client.right, frame.bottom});
            if (IntersectRect(&intersection, &dirty, &frame)) {
                BITMAPINFO bitmap{};
                bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bitmap.bmiHeader.biWidth = result.width;
                bitmap.bmiHeader.biHeight = -result.height;
                bitmap.bmiHeader.biPlanes = 1;
                bitmap.bmiHeader.biBitCount = 32;
                bitmap.bmiHeader.biCompression = BI_RGB;
                SetStretchBltMode(context, COLORONCOLOR);
                StretchDIBits(context, left, top, shownWidth, shownHeight, 0, 0, result.width, result.height,
                              displayedPixels.data(), &bitmap, DIB_RGB_COLORS, SRCCOPY);
            }
        }
        const SelectObjectGuard font(context, interfaceFont.Get());
        SetBkMode(context, TRANSPARENT);
        SetTextColor(context, RGB(235, 235, 240));
        const auto progress = ProgressArea();
        if (IntersectRect(&intersection, &dirty, &progress)) { PaintProgress(context); }
        RECT informationArea{Scale(12), imageHeight + Scale(35), client.right - Scale(12), imageHeight + Scale(58)};
        const unsigned shownFrame = pendingFrameSeek.value_or(displayedTiming.frameIndex) + 1;
        const std::wstring frameBadge =
            english ? (L"Frame " + std::to_wstring(shownFrame) + L"/" + std::to_wstring(result.frameCount))
                    : (L"第 " + std::to_wstring(shownFrame) + L"/" + std::to_wstring(result.frameCount) + L" 帧");
        const std::wstring compactInfo = std::to_wstring(result.width) + L"×" + std::to_wstring(result.height) +
                                         L" · " + frameBadge + L" · " + sizeText;
        const std::wstring selection = (english ? L"Keep " : L"保留 ") + FormatTime(trimBegin) + L" – " +
                                       FormatTime(trimEnd) + L" · " + frameBadge;
        const wchar_t* status = !displayedPixels.empty() ? compactInfo.c_str() : information.c_str();
        if (SelectedTrim()) { status = selection.c_str(); }
        if (saving) {
            status = english ? L"Saving…" : L"正在保存…";
        } else if (copying) {
            status = english ? L"Copying GIF…" : L"正在复制 GIF…";
        } else if (HasPendingSeek() && activeTrimHandle == TrimHandle::None) {
            status = english ? L"Seeking…" : L"正在跳转…";
        } else if (const auto hint = ActionHint()) {
            status = hint;
        } else if (!outputStatus.empty()) {
            status = outputStatus.c_str();
        } else if (playbackUnavailable) {
            status = english ? L"Preview unavailable" : L"无法预览";
        }
        DrawTextW(context, status, -1, &informationArea,
                  DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        const auto actions = LayoutActions();
        const auto drawAction = [&](const RECT& bounds, ToolbarIcon icon, COLORREF color) {
            if (!IntersectRect(&intersection, &dirty, &bounds)) { return; }
            SetDCBrushColor(context, color);
            FillRect(context, &bounds, brush);
            DrawToolbarIcon(context, bounds, icon, dpi, iconPen.Get());
        };
        const auto neutral = [&](PreviewAction action) {
            return hoveredAction == action ? RGB(75, 78, 85) : RGB(60, 65, 75);
        };
        drawAction(actions.clipboard, ToolbarIcon::Copy,
                   hoveredAction == PreviewAction::Copy ? RGB(43, 109, 199) : RGB(33, 90, 173));
        drawAction(actions.trimStart, ToolbarIcon::TrimStart, neutral(PreviewAction::TrimStart));
        drawAction(actions.trimEnd, ToolbarIcon::TrimEnd, neutral(PreviewAction::TrimEnd));
        drawAction(actions.resetTrim, ToolbarIcon::Reset, neutral(PreviewAction::ResetTrim));
        drawAction(actions.prevFrame, ToolbarIcon::PrevFrame, neutral(PreviewAction::PrevFrame));
        drawAction(actions.playPause, paused ? ToolbarIcon::Play : ToolbarIcon::Pause,
                   neutral(PreviewAction::PlayPause));
        drawAction(actions.nextFrame, ToolbarIcon::NextFrame, neutral(PreviewAction::NextFrame));
        drawAction(actions.save, ToolbarIcon::Save, neutral(PreviewAction::Save));
        drawAction(actions.discard, ToolbarIcon::Cancel, neutral(PreviewAction::Discard));
    }
    void Paint(HDC context, const RECT* update = nullptr) {
        RECT client{};
        GetClientRect(Handle(), &client);
        RECT dirty{};
        if (!IntersectRect(&dirty, &client, update ? update : &client)) { return; }
        if (!update) {
            DrawClient(context, client, dirty);
            return;
        } // WM_PRINTCLIENT supplies its own surface.

        constexpr std::int64_t maximumBufferPixels = 64 * 1024 * 1024 / sizeof(std::uint32_t);
        if (static_cast<std::int64_t>(client.right) * client.bottom > maximumBufferPixels) {
            paintBuffer.reset();
            DrawClient(context, client, dirty);
            return;
        }
        if (!paintBuffer || paintBuffer->Width() != client.right || paintBuffer->Height() != client.bottom) {
            try {
                paintBuffer.emplace(client.right, client.bottom);
            } catch (const std::exception&) {
                DrawClient(context, client, dirty);
                return;
            }
        }
        // Fill and scale off-screen so intermediate draws cannot flash on the window.
        const auto bufferedContext = paintBuffer->DeviceContext();
        DrawClient(bufferedContext, client, dirty);
        if (!BitBlt(context, dirty.left, dirty.top, dirty.right - dirty.left, dirty.bottom - dirty.top, bufferedContext,
                    dirty.left, dirty.top, SRCCOPY)) {
            throw std::runtime_error("Present GIF preview failed");
        }
    }
    LRESULT OnMessage(UINT message, WPARAM parameter, LPARAM data) override {
        try {
            switch (message) {
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT paint{};
                const auto context = BeginPaint(Handle(), &paint);
                try {
                    Paint(context, &paint.rcPaint);
                } catch (...) {
                    EndPaint(Handle(), &paint);
                    throw;
                }
                EndPaint(Handle(), &paint);
                return 0;
            }
            case WM_PRINTCLIENT:
                Paint(reinterpret_cast<HDC>(parameter));
                return 0;
            case WM_TIMER:
            case WorkerUpdated:
                Advance();
                return 0;
            case WM_SIZE:
                SetHoveredAction(PreviewAction::None);
                InvalidateRect(Handle(), nullptr, FALSE);
                return 0;
            case WM_GETMINMAXINFO: {
                const auto minimum = OuterSize(Scale(472), Scale(180));
                auto& sizes = *reinterpret_cast<MINMAXINFO*>(data);
                sizes.ptMinTrackSize.x = std::max(sizes.ptMinTrackSize.x, minimum.cx);
                sizes.ptMinTrackSize.y = std::max(sizes.ptMinTrackSize.y, minimum.cy);
                return 0;
            }
            case WM_DPICHANGED: {
                SetHoveredAction(PreviewAction::None);
                UpdateDpi(HIWORD(parameter));
                const auto& suggested = *reinterpret_cast<const RECT*>(data);
                if (!SetWindowPos(Handle(), nullptr, suggested.left, suggested.top, suggested.right - suggested.left,
                                  suggested.bottom - suggested.top, SWP_NOZORDER | SWP_NOACTIVATE)) {
                    throw std::runtime_error("Cannot resize GIF preview for its DPI");
                }
                InvalidateRect(Handle(), nullptr, FALSE);
                return 0;
            }
            case WM_CLOSE:
                Discard();
                return 0;
            case WM_KEYDOWN:
                if (parameter == VK_SPACE) {
                    if (!Busy() && !scrubPosition) { SetPaused(!paused); }
                    return 0;
                }
                if (parameter == VK_LEFT || parameter == VK_RIGHT) {
                    const std::int64_t step = (GetKeyState(VK_SHIFT) & 0x8000) != 0 ? 5 : 1;
                    StepFrame(parameter == VK_LEFT ? -step : step);
                    return 0;
                }
                if (parameter == VK_HOME) {
                    StepFrame(-static_cast<std::int64_t>(result.frameCount));
                    return 0;
                }
                if (parameter == VK_END) {
                    StepFrame(static_cast<std::int64_t>(result.frameCount));
                    return 0;
                }
                if (parameter == VK_ESCAPE) {
                    Discard();
                    return 0;
                }
                if (parameter == VK_OEM_4) {
                    Trim(PreviewAction::TrimStart);
                    return 0;
                }
                if (parameter == VK_OEM_6) {
                    Trim(PreviewAction::TrimEnd);
                    return 0;
                }
                if (parameter == 'R' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                    Trim(PreviewAction::ResetTrim);
                    return 0;
                }
                if (parameter == 'S' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                    Save();
                    return 0;
                }
                if (parameter == 'C' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                    constexpr LPARAM wasAlreadyDown = 1L << 30;
                    if ((data & wasAlreadyDown) == 0) { Copy(); }
                    return 0;
                }
                break;
            case WM_LBUTTONDOWN: {
                const POINT point{GET_X_LPARAM(data), GET_Y_LPARAM(data)};
                if (Busy() || closed) { return 0; }
                const auto track = ProgressTrack();
                if (!playbackUnavailable && PtInRect(&track, point)) {
                    pressedAction = PreviewAction::None;
                    SetHoveredAction(PreviewAction::None);
                    const auto handle = TrimHandleAt(point);
                    if (handle != TrimHandle::None) {
                        activeTrimHandle = handle;
                        SetHoveredTrimHandle(handle);
                        trimDragStartX = point.x;
                        trimDragMoved = false;
                        resumeAfterScrub = !paused;
                        SetPaused(true);
                        SetCapture(Handle());
                        if (GetCapture() != Handle()) {
                            activeTrimHandle = TrimHandle::None;
                            RequestSeek(SeekPosition(point.x));
                            if (resumeAfterScrub) { SetPaused(false); }
                        }
                        InvalidateProgress();
                        return 0;
                    }
                    resumeAfterScrub = !paused;
                    SetPaused(true);
                    scrubPosition = SeekPosition(point.x);
                    SetCapture(Handle());
                    if (GetCapture() != Handle()) { FinishScrub(true); }
                    InvalidateProgress();
                    return 0;
                }
                const auto action = ActionAt(point);
                if (action != PreviewAction::None) {
                    pressedAction = action;
                    SetCapture(Handle());
                    SetHoveredAction(action);
                }
                return 0;
            }
            case WM_MOUSEMOVE: {
                const POINT point{GET_X_LPARAM(data), GET_Y_LPARAM(data)};
                if (activeTrimHandle != TrimHandle::None) {
                    if (!trimDragMoved && std::abs(point.x - trimDragStartX) >= Scale(3)) { trimDragMoved = true; }
                    if (trimDragMoved) {
                        const auto snapped = SnapTrimBoundary(activeTrimHandle, SeekPosition(point.x));
                        bool changed = false;
                        if (activeTrimHandle == TrimHandle::Start && snapped != trimBegin && snapped < trimEnd) {
                            trimBegin = snapped;
                            changed = true;
                        } else if (activeTrimHandle == TrimHandle::End && snapped != trimEnd && snapped > trimBegin) {
                            trimEnd = snapped;
                            changed = true;
                        }
                        if (changed) {
                            outputStatus.clear();
                            const auto previewTime = activeTrimHandle == TrimHandle::Start
                                                         ? trimBegin
                                                         : std::max<std::int64_t>(0, trimEnd - 1);
                            RequestSeek(previewTime);
                            Schedule();
                            InvalidateProgress();
                        }
                    }
                } else if (scrubPosition) {
                    scrubPosition = SeekPosition(point.x);
                    InvalidateProgress();
                } else if (pressedAction != PreviewAction::None) {
                    SetHoveredAction(ActionAt(point) == pressedAction ? pressedAction : PreviewAction::None);
                } else {
                    UpdateActionHover(point);
                }
                return 0;
            }
            case WM_SETCURSOR:
                if (reinterpret_cast<HWND>(parameter) == Handle() && LOWORD(data) == HTCLIENT) {
                    POINT cursorPos{};
                    GetCursorPos(&cursorPos);
                    ScreenToClient(Handle(), &cursorPos);
                    if (activeTrimHandle != TrimHandle::None ||
                        (!scrubPosition && pressedAction == PreviewAction::None &&
                         TrimHandleAt(cursorPos) != TrimHandle::None)) {
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                        return TRUE;
                    }
                    if (!Busy() && ActionAt(cursorPos) != PreviewAction::None) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        return TRUE;
                    }
                }
                break;
            case WM_MOUSELEAVE:
                if (pressedAction == PreviewAction::None) { SetHoveredAction(PreviewAction::None); }
                if (activeTrimHandle == TrimHandle::None) { SetHoveredTrimHandle(TrimHandle::None); }
                return 0;
            case WM_CANCELMODE:
            case WM_CAPTURECHANGED:
                pressedAction = PreviewAction::None;
                activeTrimHandle = TrimHandle::None;
                trimDragMoved = false;
                FinishScrub(false);
                SetHoveredAction(PreviewAction::None);
                SetHoveredTrimHandle(TrimHandle::None);
                break;
            case WM_LBUTTONUP: {
                const POINT point{GET_X_LPARAM(data), GET_Y_LPARAM(data)};
                if (activeTrimHandle != TrimHandle::None) {
                    const auto handle = std::exchange(activeTrimHandle, TrimHandle::None);
                    const bool moved = std::exchange(trimDragMoved, false);
                    if (GetCapture() == Handle()) { ReleaseCapture(); }
                    if (!moved) {
                        const auto target = SeekPosition(point.x);
                        RequestSeek(target);
                        if (resumeAfterScrub && target != duration) { SetPaused(false); }
                    } else {
                        const auto snapped = SnapTrimBoundary(handle, SeekPosition(point.x));
                        if (handle == TrimHandle::Start && snapped < trimEnd) {
                            trimBegin = snapped;
                        } else if (handle == TrimHandle::End && snapped > trimBegin) {
                            trimEnd = snapped;
                        }
                        const auto previewTime =
                            handle == TrimHandle::Start ? trimBegin : std::max<std::int64_t>(0, trimEnd - 1);
                        RequestSeek(previewTime);
                    }
                    Schedule();
                    InvalidateFooter();
                    return 0;
                }
                if (scrubPosition) {
                    scrubPosition = SeekPosition(point.x);
                    FinishScrub(true);
                    return 0;
                }
                const auto pressed = std::exchange(pressedAction, PreviewAction::None);
                if (GetCapture() == Handle()) { ReleaseCapture(); }
                if (pressed == PreviewAction::None || ActionAt(point) != pressed) { return 0; }
                const std::int64_t step = (GetKeyState(VK_SHIFT) & 0x8000) != 0 ? 5 : 1;
                switch (pressed) {
                case PreviewAction::Copy:
                    Copy();
                    break;
                case PreviewAction::TrimStart:
                case PreviewAction::TrimEnd:
                case PreviewAction::ResetTrim:
                    Trim(pressed);
                    break;
                case PreviewAction::PrevFrame:
                    StepFrame(-step);
                    break;
                case PreviewAction::PlayPause:
                    if (!Busy() && !scrubPosition) { SetPaused(!paused); }
                    break;
                case PreviewAction::NextFrame:
                    StepFrame(step);
                    break;
                case PreviewAction::Save:
                    Save();
                    break;
                case PreviewAction::Discard:
                    Discard();
                    break;
                default:
                    break;
                }
                return 0;
            }
            }
        } catch (const std::exception& error) {
            SetPaused(true);
            outputStatus = ExceptionMessage(error);
            // A persistent paint failure must not schedule an endless repaint loop.
            if (message != WM_PAINT && message != WM_PRINTCLIENT) { InvalidateRect(Handle(), nullptr, FALSE); }
            return 0;
        }
        return Window::OnMessage(message, parameter, data);
    }
};

GifPreview::GifPreview(RecordingResult result, Config::Save, HWND owner, UINT closedMessage,
                       GifSavePathCallback chooseSavePath, bool english) {
    auto temporary = std::move(result.path);
    try {
        implementation_ = std::make_unique<Implementation>(std::move(result), temporary, owner, closedMessage,
                                                           std::move(chooseSavePath), english);
    } catch (...) {
        static_cast<void>(RemoveFileQuietly(temporary));
        throw;
    }
}
GifPreview::~GifPreview() = default;
void GifPreview::Show() {
    implementation_->Show();
}
void GifPreview::RequestDiscard(bool closePins) {
    implementation_->Discard(closePins);
}
void GifPreview::PreserveTemporaryForSessionEnd() noexcept {
    implementation_->sessionEnded = true;
    implementation_->closed = true;
    implementation_->JoinWorker();
    implementation_->ownsTemporary = false;
    implementation_->paused = true;
    if (implementation_->Handle()) { KillTimer(implementation_->Handle(), PlaybackTimer); }
}
HWND GifPreview::Handle() const noexcept {
    return implementation_->Handle();
}
bool GifPreview::Closed() const noexcept {
    return implementation_->closed;
}
bool GifPreview::Busy() const noexcept {
    return implementation_->Busy();
}

} // namespace vispick
