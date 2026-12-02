#pragma once

#include <windows.h>
#include <compare>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace vispick {

struct OcrWord {
    std::wstring text;
    RECT bounds{}; // Image pixel coordinates, right/bottom exclusive.
};

struct OcrLine {
    std::vector<OcrWord> words;
    RECT bounds{}; // Union of word bounds in image pixel coordinates.
};

struct OcrDocument {
    int imageWidth = 0;
    int imageHeight = 0;
    std::vector<OcrLine> lines;

    [[nodiscard]] bool Empty() const noexcept;
    [[nodiscard]] std::wstring FullText() const;
};

struct OcrCursor {
    std::size_t line = 0;
    std::size_t word = 0;
    std::size_t offset = 0; // UTF-16 code unit offset on a codepoint boundary.

    auto operator<=>(const OcrCursor&) const = default;
};

struct OcrRange {
    OcrCursor start;
    OcrCursor end;
};

class OcrSelection {
public:
    void SetDocument(OcrDocument document);
    void Clear() noexcept;
    void ClearSelection() noexcept;

    [[nodiscard]] const OcrDocument& Document() const noexcept { return document_; }
    [[nodiscard]] bool HasText() const noexcept { return !document_.Empty(); }
    [[nodiscard]] bool HasSelection() const noexcept;
    [[nodiscard]] bool Dragging() const noexcept { return dragging_; }

    [[nodiscard]] bool HitTestWord(POINT imagePoint, int padding = 3) const noexcept;
    [[nodiscard]] std::optional<OcrCursor> NearestCursor(POINT imagePoint) const noexcept;

    bool BeginDrag(POINT imagePoint);
    bool UpdateDrag(POINT imagePoint);
    void EndDrag() noexcept;

    bool SelectWordOrLineAt(POINT imagePoint);
    bool SelectLineAt(POINT imagePoint);
    bool SelectAll();

    [[nodiscard]] std::wstring SelectedText() const;
    [[nodiscard]] std::wstring CopyableText() const;
    [[nodiscard]] std::vector<RECT> SelectedRects() const;

private:
    OcrDocument document_;
    std::optional<OcrCursor> anchor_;
    std::optional<OcrRange> range_;
    bool dragging_ = false;
};

[[nodiscard]] std::wstring JoinOcrLineRange(const std::vector<OcrWord>& words, std::size_t firstWord,
                                            std::size_t firstOffset, std::size_t lastWord, std::size_t lastOffset);

[[nodiscard]] RECT MapImageRectToDisplay(RECT imageRect, SIZE imageSize, RECT displayBounds) noexcept;
[[nodiscard]] POINT MapDisplayPointToImage(POINT displayPoint, RECT displayBounds, SIZE imageSize) noexcept;

} // namespace vispick
