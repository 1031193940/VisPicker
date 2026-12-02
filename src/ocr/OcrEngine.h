#pragma once

#include "imaging/Bitmap.h"
#include "ocr/OcrSelection.h"

#include <windows.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace vispick {

enum class OcrStatus { Ok, Unavailable, Cancelled, Failed };

struct OcrResponse {
    OcrStatus status = OcrStatus::Unavailable;
    OcrDocument document;
    std::wstring error;
};

struct OcrJobResult {
    std::uint64_t generation = 0;
    OcrResponse response;
};

// Checks at runtime (via dynamically loaded combase.dll) whether Windows 10/11
// built-in OCR (Windows.Media.Ocr) is available with an installed recognizer.
[[nodiscard]] bool OcrAvailable() noexcept;

// Recognizes text from a straight BGRA image using Windows 10/11 built-in OCR
// loaded dynamically at runtime. Safe to invoke on a background worker thread.
// If cancelEvent is signalled during recognition, returns OcrStatus::Cancelled.
[[nodiscard]] OcrResponse RecognizeText(BitmapView image, HANDLE cancelEvent = nullptr) noexcept;

// Lazily-started single-thread asynchronous OCR worker owned by a UI window.
// Allocates no thread or OS handles until Start() is called, supports instant
// cancellation of in-flight requests, and joins safely on destruction.
class OcrWorker final {
public:
    OcrWorker();
    ~OcrWorker();
    OcrWorker(const OcrWorker&) = delete;
    OcrWorker& operator=(const OcrWorker&) = delete;

    std::uint64_t Start(Bitmap image, HWND notifyWindow, UINT readyMessage);
    void Cancel() noexcept;
    void Stop() noexcept;
    [[nodiscard]] bool Busy() const noexcept;
    [[nodiscard]] std::uint64_t Generation() const noexcept;
    [[nodiscard]] std::optional<OcrJobResult> TakeResult() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace vispick
