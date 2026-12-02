// WinRT COM ABI headers define pure virtual interfaces only. All WinRT entry
// points are resolved dynamically from system32\combase.dll so the product
// binary preserves zero static WinRT imports and runs cleanly on Windows 7.
#include "ocr/OcrEngine.h"

#include "imaging/ImageCodec.h"

#pragma warning(push)
#pragma warning(disable : 6553)
#include <asyncinfo.h>
#include <inspectable.h>
#include <robuffer.h>
#include <windows.foundation.h>
#include <windows.graphics.imaging.h>
#include <windows.media.ocr.h>
#include <windows.storage.streams.h>
#include <wrl/client.h>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace vispick {
namespace {

using Microsoft::WRL::ComPtr;
namespace OcrAbi = ABI::Windows::Media::Ocr;
namespace ImagingAbi = ABI::Windows::Graphics::Imaging;
namespace StreamsAbi = ABI::Windows::Storage::Streams;
namespace FoundationAbi = ABI::Windows::Foundation;
namespace CollectionsAbi = ABI::Windows::Foundation::Collections;
namespace GlobalizationAbi = ABI::Windows::Globalization;

enum class RoInitType : int { SingleThreaded = 0, MultiThreaded = 1 };

using RoInitializeFn = HRESULT(WINAPI*)(RoInitType);
using RoUninitializeFn = void(WINAPI*)();
using RoGetActivationFactoryFn = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
using WindowsCreateStringReferenceFn = HRESULT(WINAPI*)(PCWSTR, UINT32, HSTRING_HEADER*, HSTRING*);
using WindowsDeleteStringFn = HRESULT(WINAPI*)(HSTRING);
using WindowsGetStringRawBufferFn = PCWSTR(WINAPI*)(HSTRING, UINT32*);

struct WinRtRuntime {
    HMODULE combase = nullptr;
    RoInitializeFn roInitialize = nullptr;
    RoUninitializeFn roUninitialize = nullptr;
    RoGetActivationFactoryFn roGetActivationFactory = nullptr;
    WindowsCreateStringReferenceFn createStringReference = nullptr;
    WindowsDeleteStringFn deleteString = nullptr;
    WindowsGetStringRawBufferFn getStringRawBuffer = nullptr;

    [[nodiscard]] bool Ready() const noexcept {
        return combase && roInitialize && roUninitialize && roGetActivationFactory && createStringReference &&
               deleteString && getStringRawBuffer;
    }
};

HMODULE LoadSystemLibrary(const wchar_t* name) noexcept {
    wchar_t directory[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(directory, MAX_PATH);
    if (!length || length >= MAX_PATH - 1) { return nullptr; }
    std::wstring path(directory, length);
    if (path.back() != L'\\') { path.push_back(L'\\'); }
    path += name;
    return LoadLibraryW(path.c_str());
}

template <typename Fn> Fn Resolve(HMODULE library, const char* symbol) noexcept {
    if (!library) { return nullptr; }
    return reinterpret_cast<Fn>(GetProcAddress(library, symbol));
}

const WinRtRuntime& Runtime() noexcept {
    static const WinRtRuntime runtime = [] {
        WinRtRuntime loaded;
        // Intentionally kept loaded for process lifetime once resolved so COM/WinRT
        // apartment objects cannot outlive combase.dll.
        loaded.combase = LoadSystemLibrary(L"combase.dll");
        if (!loaded.combase) { return loaded; }
        loaded.roInitialize = Resolve<RoInitializeFn>(loaded.combase, "RoInitialize");
        loaded.roUninitialize = Resolve<RoUninitializeFn>(loaded.combase, "RoUninitialize");
        loaded.roGetActivationFactory = Resolve<RoGetActivationFactoryFn>(loaded.combase, "RoGetActivationFactory");
        loaded.createStringReference =
            Resolve<WindowsCreateStringReferenceFn>(loaded.combase, "WindowsCreateStringReference");
        loaded.deleteString = Resolve<WindowsDeleteStringFn>(loaded.combase, "WindowsDeleteString");
        loaded.getStringRawBuffer = Resolve<WindowsGetStringRawBufferFn>(loaded.combase, "WindowsGetStringRawBuffer");
        return loaded;
    }();
    return runtime;
}

class RoScope final {
public:
    explicit RoScope(const WinRtRuntime& runtime) noexcept : runtime_(runtime) {
        hr_ = runtime_.roInitialize(RoInitType::MultiThreaded);
        initialized_ = SUCCEEDED(hr_);
    }
    ~RoScope() {
        if (initialized_) { runtime_.roUninitialize(); }
    }
    RoScope(const RoScope&) = delete;
    RoScope& operator=(const RoScope&) = delete;

    [[nodiscard]] bool Usable() const noexcept { return initialized_ || hr_ == RPC_E_CHANGED_MODE; }

private:
    const WinRtRuntime& runtime_;
    HRESULT hr_ = E_FAIL;
    bool initialized_ = false;
};

class HStringRef final {
public:
    HStringRef(const WinRtRuntime& runtime, const wchar_t* value, const UINT32 length) noexcept {
        hr_ = runtime.createStringReference(value, length, &header_, &handle_);
    }
    template <std::size_t N>
    HStringRef(const WinRtRuntime& runtime, const wchar_t (&literal)[N]) noexcept
        : HStringRef(runtime, literal, static_cast<UINT32>(N - 1)) {}

    [[nodiscard]] HRESULT Status() const noexcept { return hr_; }
    [[nodiscard]] HSTRING Get() const noexcept { return handle_; }

private:
    HSTRING_HEADER header_{};
    HSTRING handle_ = nullptr;
    HRESULT hr_ = E_FAIL;
};

class OwnedHString final {
public:
    explicit OwnedHString(const WinRtRuntime& runtime) noexcept : runtime_(runtime) {}
    ~OwnedHString() { Reset(); }
    OwnedHString(const OwnedHString&) = delete;
    OwnedHString& operator=(const OwnedHString&) = delete;

    [[nodiscard]] HSTRING* Put() noexcept {
        Reset();
        return &value_;
    }
    [[nodiscard]] std::wstring ToString() const {
        if (!value_) { return {}; }
        UINT32 length = 0;
        const PCWSTR raw = runtime_.getStringRawBuffer(value_, &length);
        return raw ? std::wstring(raw, length) : std::wstring{};
    }

private:
    void Reset() noexcept {
        if (value_) {
            runtime_.deleteString(value_);
            value_ = nullptr;
        }
    }

    const WinRtRuntime& runtime_;
    HSTRING value_ = nullptr;
};

template <typename Interface, std::size_t N>
HRESULT ActivateFactory(const WinRtRuntime& runtime, const wchar_t (&className)[N],
                        ComPtr<Interface>& outFactory) noexcept {
    const HStringRef name(runtime, className);
    if (FAILED(name.Status())) { return name.Status(); }
    return runtime.roGetActivationFactory(name.Get(), __uuidof(Interface),
                                          reinterpret_cast<void**>(outFactory.ReleaseAndGetAddressOf()));
}

using OcrAsyncOp = FoundationAbi::IAsyncOperation<OcrAbi::OcrResult*>;
using OcrCompletedHandlerBase = FoundationAbi::IAsyncOperationCompletedHandler<OcrAbi::OcrResult*>;

// Agile WinRT completion callback holding its own Win32 event handle so early
// cancellation never leaves dangling pointers for an in-flight WinRT callback.
class OcrCompletionHandler final : public OcrCompletedHandlerBase, public IAgileObject {
public:
    OcrCompletionHandler() noexcept : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~OcrCompletionHandler() {
        if (event_) { CloseHandle(event_); }
    }
    OcrCompletionHandler(const OcrCompletionHandler&) = delete;
    OcrCompletionHandler& operator=(const OcrCompletionHandler&) = delete;

    [[nodiscard]] HANDLE Event() const noexcept { return event_; }
    [[nodiscard]] AsyncStatus Status() const noexcept { return status_.load(std::memory_order_acquire); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) noexcept override {
        if (!object) { return E_POINTER; }
        *object = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(OcrCompletedHandlerBase)) {
            *object = static_cast<OcrCompletedHandlerBase*>(this);
        } else if (riid == __uuidof(IAgileObject)) {
            *object = static_cast<IAgileObject*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return refCount_.fetch_add(1, std::memory_order_relaxed) + 1; }

    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const ULONG remaining = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) { delete this; }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE Invoke(OcrAsyncOp*, AsyncStatus asyncStatus) noexcept override {
        status_.store(asyncStatus, std::memory_order_release);
        if (event_) { SetEvent(event_); }
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1};
    std::atomic<AsyncStatus> status_{AsyncStatus::Started};
    HANDLE event_ = nullptr;
};

HRESULT CreateOcrEngine(const WinRtRuntime& runtime, ComPtr<OcrAbi::IOcrEngineStatics>& statics,
                        ComPtr<OcrAbi::IOcrEngine>& engine) noexcept {
    HRESULT hr = ActivateFactory(runtime, RuntimeClass_Windows_Media_Ocr_OcrEngine, statics);
    if (FAILED(hr) || !statics) { return FAILED(hr) ? hr : E_FAIL; }
    hr = statics->TryCreateFromUserProfileLanguages(engine.ReleaseAndGetAddressOf());
    if (SUCCEEDED(hr) && engine) { return S_OK; }

    // Fallback when user profile language has no OCR pack installed: pick the
    // first available installed recognizer language.
    ComPtr<CollectionsAbi::IVectorView<GlobalizationAbi::Language*>> languages;
    hr = statics->get_AvailableRecognizerLanguages(languages.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !languages) { return E_FAIL; }
    UINT32 count = 0;
    hr = languages->get_Size(&count);
    if (FAILED(hr) || count == 0) { return E_FAIL; }
    for (UINT32 index = 0; index < count; ++index) {
        ComPtr<GlobalizationAbi::ILanguage> language;
        if (FAILED(languages->GetAt(index, language.ReleaseAndGetAddressOf())) || !language) { continue; }
        hr = statics->TryCreateFromLanguage(language.Get(), engine.ReleaseAndGetAddressOf());
        if (SUCCEEDED(hr) && engine) { return S_OK; }
    }
    return E_FAIL;
}

std::uint32_t CompositeOpaqueOnWhite(const std::uint32_t pixel) noexcept {
    const std::uint32_t alpha = pixel >> 24U;
    if (alpha == 255U) { return pixel; }
    const std::uint32_t blue = ((pixel & 255U) * alpha + 255U * (255U - alpha) + 127U) / 255U;
    const std::uint32_t green = (((pixel >> 8U) & 255U) * alpha + 255U * (255U - alpha) + 127U) / 255U;
    const std::uint32_t red = (((pixel >> 16U) & 255U) * alpha + 255U * (255U - alpha) + 127U) / 255U;
    return 0xFF000000U | (red << 16U) | (green << 8U) | blue;
}

struct PreparedOcrBitmap {
    Bitmap pixels;
    int padLeft = 0;
    int padTop = 0;
    double scaleBackX = 1.0;
    double scaleBackY = 1.0;
};

PreparedOcrBitmap PrepareOcrBitmap(const BitmapView source, const UINT32 maxDimension) {
    PreparedOcrBitmap prepared;
    const int limit = static_cast<int>(std::clamp<UINT32>(maxDimension, 256U, 8192U));
    Bitmap working;
    BitmapView active = source;
    if (source.Width() > limit || source.Height() > limit) {
        const double factor = std::min(static_cast<double>(limit) / static_cast<double>(source.Width()),
                                       static_cast<double>(limit) / static_cast<double>(source.Height()));
        const int scaledWidth = std::max(1, static_cast<int>(std::lround(source.Width() * factor)));
        const int scaledHeight = std::max(1, static_cast<int>(std::lround(source.Height() * factor)));
        working = ScaleImage(source, scaledWidth, scaledHeight, ImageInterpolation::Fant);
        active = working.View();
        prepared.scaleBackX = static_cast<double>(source.Width()) / static_cast<double>(scaledWidth);
        prepared.scaleBackY = static_cast<double>(source.Height()) / static_cast<double>(scaledHeight);
    }

    // Windows OCR can drop text when an image is smaller than ~40px in either
    // dimension. Pad tiny snippets using the corner pixel so coordinates map
    // back cleanly without blurring 1px strokes.
    constexpr int minOcrSide = 64;
    if (active.Width() < minOcrSide || active.Height() < minOcrSide) {
        prepared.padLeft = active.Width() < minOcrSide ? (minOcrSide - active.Width()) / 2 : 0;
        prepared.padTop = active.Height() < minOcrSide ? (minOcrSide - active.Height()) / 2 : 0;
        const int outWidth = std::min(limit, active.Width() + prepared.padLeft * 2);
        const int outHeight = std::min(limit, active.Height() + prepared.padTop * 2);
        prepared.pixels = Bitmap(outWidth, outHeight);
        const std::uint32_t background = CompositeOpaqueOnWhite(active.Row(0)[0]);
        std::fill(prepared.pixels.Pixels().begin(), prepared.pixels.Pixels().end(), background);
        for (int row = 0; row < active.Height(); ++row) {
            const auto* src = active.Row(row);
            auto* dst = prepared.pixels.Row(row + prepared.padTop) + prepared.padLeft;
            for (int col = 0; col < active.Width(); ++col) { dst[col] = CompositeOpaqueOnWhite(src[col]); }
        }
    } else {
        prepared.pixels = Bitmap(active.Width(), active.Height());
        for (int row = 0; row < active.Height(); ++row) {
            const auto* src = active.Row(row);
            auto* dst = prepared.pixels.Row(row);
            for (int col = 0; col < active.Width(); ++col) { dst[col] = CompositeOpaqueOnWhite(src[col]); }
        }
    }
    return prepared;
}

HRESULT CreateSoftwareBitmap(const WinRtRuntime& runtime, const BitmapView image,
                             ComPtr<ImagingAbi::ISoftwareBitmap>& outBitmap) noexcept {
    ComPtr<StreamsAbi::IBufferFactory> bufferFactory;
    HRESULT hr = ActivateFactory(runtime, RuntimeClass_Windows_Storage_Streams_Buffer, bufferFactory);
    if (FAILED(hr) || !bufferFactory) { return FAILED(hr) ? hr : E_FAIL; }

    const auto byteCount = image.Pixels().size_bytes();
    if (byteCount == 0 || byteCount > (std::numeric_limits<UINT32>::max)()) { return E_INVALIDARG; }

    ComPtr<StreamsAbi::IBuffer> buffer;
    hr = bufferFactory->Create(static_cast<UINT32>(byteCount), buffer.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !buffer) { return FAILED(hr) ? hr : E_FAIL; }

    ComPtr<::Windows::Storage::Streams::IBufferByteAccess> byteAccess;
    hr = buffer.As(&byteAccess);
    if (FAILED(hr) || !byteAccess) { return FAILED(hr) ? hr : E_FAIL; }

    byte* raw = nullptr;
    hr = byteAccess->Buffer(&raw);
    if (FAILED(hr) || !raw) { return FAILED(hr) ? hr : E_FAIL; }
    std::memcpy(raw, image.Pixels().data(), byteCount);

    hr = buffer->put_Length(static_cast<UINT32>(byteCount));
    if (FAILED(hr)) { return hr; }

    ComPtr<ImagingAbi::ISoftwareBitmapStatics> bitmapStatics;
    hr = ActivateFactory(runtime, RuntimeClass_Windows_Graphics_Imaging_SoftwareBitmap, bitmapStatics);
    if (FAILED(hr) || !bitmapStatics) { return FAILED(hr) ? hr : E_FAIL; }

    return bitmapStatics->CreateCopyWithAlphaFromBuffer(
        buffer.Get(), ImagingAbi::BitmapPixelFormat_Bgra8, image.Width(), image.Height(),
        ImagingAbi::BitmapAlphaMode_Premultiplied, outBitmap.ReleaseAndGetAddressOf());
}

void CloseIfClosable(IInspectable* object) noexcept {
    if (!object) { return; }
    ComPtr<FoundationAbi::IClosable> closable;
    if (SUCCEEDED(object->QueryInterface(__uuidof(FoundationAbi::IClosable),
                                         reinterpret_cast<void**>(closable.ReleaseAndGetAddressOf()))) &&
        closable) {
        static_cast<void>(closable->Close());
    }
}

RECT MapOcrRect(const FoundationAbi::Rect& rect, const PreparedOcrBitmap& prepared, const int sourceWidth,
                const int sourceHeight) noexcept {
    const double rawLeft = (static_cast<double>(rect.X) - prepared.padLeft) * prepared.scaleBackX;
    const double rawTop = (static_cast<double>(rect.Y) - prepared.padTop) * prepared.scaleBackY;
    const double rawRight = (static_cast<double>(rect.X) + rect.Width - prepared.padLeft) * prepared.scaleBackX;
    const double rawBottom = (static_cast<double>(rect.Y) + rect.Height - prepared.padTop) * prepared.scaleBackY;
    const LONG left = std::clamp<LONG>(static_cast<LONG>(std::floor(rawLeft)), 0, sourceWidth);
    const LONG top = std::clamp<LONG>(static_cast<LONG>(std::floor(rawTop)), 0, sourceHeight);
    const LONG right =
        std::clamp<LONG>(static_cast<LONG>(std::ceil(rawRight)), std::min<LONG>(left + 1, sourceWidth), sourceWidth);
    const LONG bottom =
        std::clamp<LONG>(static_cast<LONG>(std::ceil(rawBottom)), std::min<LONG>(top + 1, sourceHeight), sourceHeight);
    return {left, top, right, bottom};
}

} // namespace

bool OcrAvailable() noexcept {
    static const bool available = []() noexcept {
        const auto& runtime = Runtime();
        if (!runtime.Ready()) { return false; }
        bool probed = false;
        try {
            // Probe on a short-lived MTA thread so calling OcrAvailable() from
            // the UI thread never alters its STA/COM apartment state.
            std::thread probe([&] {
                const RoScope scope(runtime);
                if (!scope.Usable()) { return; }
                ComPtr<OcrAbi::IOcrEngineStatics> statics;
                ComPtr<OcrAbi::IOcrEngine> engine;
                probed = SUCCEEDED(CreateOcrEngine(runtime, statics, engine)) && engine != nullptr;
            });
            probe.join();
        } catch (...) { return false; }
        return probed;
    }();
    return available;
}

OcrResponse RecognizeText(const BitmapView image, const HANDLE cancelEvent) noexcept {
    OcrResponse response;
    if (image.Empty()) {
        response.status = OcrStatus::Ok;
        return response;
    }
    const auto& runtime = Runtime();
    if (!runtime.Ready()) {
        response.status = OcrStatus::Unavailable;
        return response;
    }
    try {
        const RoScope scope(runtime);
        if (!scope.Usable()) {
            response.status = OcrStatus::Unavailable;
            return response;
        }
        ComPtr<OcrAbi::IOcrEngineStatics> statics;
        ComPtr<OcrAbi::IOcrEngine> engine;
        if (FAILED(CreateOcrEngine(runtime, statics, engine)) || !engine) {
            response.status = OcrStatus::Unavailable;
            return response;
        }
        if (cancelEvent && WaitForSingleObject(cancelEvent, 0) == WAIT_OBJECT_0) {
            response.status = OcrStatus::Cancelled;
            return response;
        }

        UINT32 maxDimension = 4096;
        static_cast<void>(statics->get_MaxImageDimension(&maxDimension));
        const PreparedOcrBitmap prepared = PrepareOcrBitmap(image, maxDimension);

        ComPtr<ImagingAbi::ISoftwareBitmap> softwareBitmap;
        HRESULT hr = CreateSoftwareBitmap(runtime, prepared.pixels.View(), softwareBitmap);
        if (FAILED(hr) || !softwareBitmap) {
            response.status = OcrStatus::Failed;
            response.error = L"Create SoftwareBitmap failed";
            return response;
        }
        struct BitmapCloser {
            IInspectable* bitmap = nullptr;
            ~BitmapCloser() { CloseIfClosable(bitmap); }
        } closer{softwareBitmap.Get()};

        ComPtr<OcrAsyncOp> operation;
        hr = engine->RecognizeAsync(softwareBitmap.Get(), operation.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !operation) {
            response.status = OcrStatus::Failed;
            response.error = L"Start Windows OCR failed";
            return response;
        }

        ComPtr<OcrCompletionHandler> handler;
        handler.Attach(new OcrCompletionHandler());
        if (!handler->Event()) {
            response.status = OcrStatus::Failed;
            response.error = L"Create OCR wait event failed";
            return response;
        }

        hr = operation->put_Completed(handler.Get());
        if (FAILED(hr)) {
            response.status = OcrStatus::Failed;
            response.error = L"Attach OCR completion handler failed";
            return response;
        }

        constexpr DWORD timeoutMs = 15000;
        DWORD waitResult = WAIT_FAILED;
        if (cancelEvent) {
            const HANDLE handles[2]{handler->Event(), cancelEvent};
            waitResult = WaitForMultipleObjects(2, handles, FALSE, timeoutMs);
        } else {
            waitResult = WaitForSingleObject(handler->Event(), timeoutMs);
        }

        if (waitResult != WAIT_OBJECT_0) {
            ComPtr<IAsyncInfo> asyncInfo;
            if (SUCCEEDED(operation.As(&asyncInfo)) && asyncInfo) { static_cast<void>(asyncInfo->Cancel()); }
            response.status = waitResult == WAIT_OBJECT_0 + 1 ? OcrStatus::Cancelled : OcrStatus::Failed;
            if (response.status == OcrStatus::Failed) { response.error = L"Windows OCR timed out"; }
            return response;
        }

        if (handler->Status() == AsyncStatus::Canceled) {
            response.status = OcrStatus::Cancelled;
            return response;
        }
        if (handler->Status() != AsyncStatus::Completed) {
            response.status = OcrStatus::Failed;
            response.error = L"Windows OCR did not complete";
            return response;
        }

        ComPtr<OcrAbi::IOcrResult> ocrResult;
        hr = operation->GetResults(ocrResult.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !ocrResult) {
            response.status = OcrStatus::Failed;
            response.error = L"Read Windows OCR result failed";
            return response;
        }

        ComPtr<CollectionsAbi::IVectorView<OcrAbi::OcrLine*>> lines;
        hr = ocrResult->get_Lines(lines.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !lines) {
            response.status = OcrStatus::Failed;
            response.error = L"Read Windows OCR lines failed";
            return response;
        }

        OcrDocument document;
        document.imageWidth = image.Width();
        document.imageHeight = image.Height();

        UINT32 lineCount = 0;
        if (SUCCEEDED(lines->get_Size(&lineCount))) {
            document.lines.reserve(lineCount);
            for (UINT32 lineIndex = 0; lineIndex < lineCount; ++lineIndex) {
                ComPtr<OcrAbi::IOcrLine> line;
                if (FAILED(lines->GetAt(lineIndex, line.ReleaseAndGetAddressOf())) || !line) { continue; }
                ComPtr<CollectionsAbi::IVectorView<OcrAbi::OcrWord*>> words;
                if (FAILED(line->get_Words(words.ReleaseAndGetAddressOf())) || !words) { continue; }
                UINT32 wordCount = 0;
                if (FAILED(words->get_Size(&wordCount)) || wordCount == 0) { continue; }

                OcrLine parsedLine;
                parsedLine.words.reserve(wordCount);
                for (UINT32 wordIndex = 0; wordIndex < wordCount; ++wordIndex) {
                    ComPtr<OcrAbi::IOcrWord> word;
                    if (FAILED(words->GetAt(wordIndex, word.ReleaseAndGetAddressOf())) || !word) { continue; }
                    OwnedHString wordText(runtime);
                    if (FAILED(word->get_Text(wordText.Put()))) { continue; }
                    auto text = wordText.ToString();
                    if (text.empty()) { continue; }
                    FoundationAbi::Rect rawBounds{};
                    if (FAILED(word->get_BoundingRect(&rawBounds))) { continue; }
                    const RECT bounds = MapOcrRect(rawBounds, prepared, image.Width(), image.Height());
                    if (IsRectEmpty(&bounds)) { continue; }
                    if (parsedLine.words.empty()) {
                        parsedLine.bounds = bounds;
                    } else {
                        UnionRect(&parsedLine.bounds, &parsedLine.bounds, &bounds);
                    }
                    parsedLine.words.push_back({std::move(text), bounds});
                }
                if (!parsedLine.words.empty()) { document.lines.push_back(std::move(parsedLine)); }
            }
        }

        response.status = OcrStatus::Ok;
        response.document = std::move(document);
        return response;
    } catch (...) {
        response.status = OcrStatus::Failed;
        response.error = L"Windows OCR threw an exception";
        return response;
    }
}

struct OcrWorker::State {
    struct Request {
        std::uint64_t generation = 0;
        Bitmap image;
        HWND notifyWindow = nullptr;
        UINT readyMessage = 0;
    };

    mutable std::mutex mutex;
    std::condition_variable changed;
    HANDLE cancelEvent = nullptr;
    std::uint64_t generation = 0;
    bool busy = false;
    bool stopping = false;
    std::optional<Request> pending;
    std::optional<OcrJobResult> completed;
    std::thread thread;

    State() {
        cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!cancelEvent) { throw std::runtime_error("Create OCR cancel event failed"); }
        thread = std::thread([this] { Run(); });
    }

    ~State() {
        {
            const std::lock_guard lock(mutex);
            stopping = true;
            ++generation;
            pending.reset();
            completed.reset();
            if (cancelEvent) { SetEvent(cancelEvent); }
        }
        changed.notify_one();
        if (thread.joinable()) { thread.join(); }
        if (cancelEvent) { CloseHandle(cancelEvent); }
    }

    void Run() noexcept {
        for (;;) {
            Request request;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [this] { return stopping || pending.has_value(); });
                if (stopping) { return; }
                request = std::move(*pending);
                pending.reset();
                if (request.generation != generation) { continue; }
                ResetEvent(cancelEvent);
            }
            OcrResponse response = RecognizeText(request.image.View(), cancelEvent);
            request.image = {};
            HWND target = nullptr;
            UINT message = 0;
            {
                const std::lock_guard lock(mutex);
                if (stopping) { return; }
                if (request.generation != generation) {
                    if (!pending) { busy = false; }
                    continue;
                }
                busy = false;
                completed = OcrJobResult{request.generation, std::move(response)};
                target = request.notifyWindow;
                message = request.readyMessage;
            }
            if (target && message) { PostMessageW(target, message, 0, 0); }
        }
    }
};

OcrWorker::OcrWorker() = default;
OcrWorker::~OcrWorker() = default;

std::uint64_t OcrWorker::Start(Bitmap image, const HWND notifyWindow, const UINT readyMessage) {
    if (!notifyWindow || readyMessage < WM_APP || readyMessage > 0xBFFF) {
        throw std::invalid_argument("Invalid OCR worker notification window or message");
    }
    if (!state_) { state_ = std::make_unique<State>(); }
    std::uint64_t id = 0;
    {
        const std::lock_guard lock(state_->mutex);
        id = ++state_->generation;
        state_->busy = true;
        state_->completed.reset();
        state_->pending = State::Request{id, std::move(image), notifyWindow, readyMessage};
        if (state_->cancelEvent) { SetEvent(state_->cancelEvent); }
    }
    state_->changed.notify_one();
    return id;
}

void OcrWorker::Cancel() noexcept {
    if (!state_) { return; }
    {
        const std::lock_guard lock(state_->mutex);
        ++state_->generation;
        state_->busy = false;
        state_->pending.reset();
        state_->completed.reset();
        if (state_->cancelEvent) { SetEvent(state_->cancelEvent); }
    }
    state_->changed.notify_one();
}

void OcrWorker::Stop() noexcept {
    state_.reset();
}

bool OcrWorker::Busy() const noexcept {
    if (!state_) { return false; }
    const std::lock_guard lock(state_->mutex);
    return state_->busy;
}

std::uint64_t OcrWorker::Generation() const noexcept {
    if (!state_) { return 0; }
    const std::lock_guard lock(state_->mutex);
    return state_->generation;
}

std::optional<OcrJobResult> OcrWorker::TakeResult() noexcept {
    if (!state_) { return std::nullopt; }
    const std::lock_guard lock(state_->mutex);
    if (!state_->completed || state_->completed->generation != state_->generation) {
        state_->completed.reset();
        return std::nullopt;
    }
    auto result = std::move(state_->completed);
    state_->completed.reset();
    return result;
}

} // namespace vispick
