#include "ocr/OcrSelection.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace vispick {
namespace {

bool IsHighSurrogate(const wchar_t unit) noexcept {
    return unit >= 0xD800 && unit <= 0xDBFF;
}

bool IsLowSurrogate(const wchar_t unit) noexcept {
    return unit >= 0xDC00 && unit <= 0xDFFF;
}

std::vector<std::size_t> CodepointBoundaries(const std::wstring_view text) {
    std::vector<std::size_t> boundaries;
    boundaries.reserve(text.size() + 1);
    std::size_t index = 0;
    while (index < text.size()) {
        boundaries.push_back(index);
        if (IsHighSurrogate(text[index]) && index + 1 < text.size() && IsLowSurrogate(text[index + 1])) {
            index += 2;
        } else {
            ++index;
        }
    }
    boundaries.push_back(text.size());
    return boundaries;
}

std::uint32_t FirstCodepoint(const std::wstring_view text) noexcept {
    if (text.empty()) { return 0; }
    if (IsHighSurrogate(text[0]) && text.size() >= 2 && IsLowSurrogate(text[1])) {
        return 0x10000U +
               ((static_cast<std::uint32_t>(text[0] - 0xD800) << 10U) | static_cast<std::uint32_t>(text[1] - 0xDC00));
    }
    return static_cast<std::uint32_t>(text[0]);
}

std::uint32_t LastCodepoint(const std::wstring_view text) noexcept {
    if (text.empty()) { return 0; }
    const std::size_t last = text.size() - 1;
    if (last >= 1 && IsLowSurrogate(text[last]) && IsHighSurrogate(text[last - 1])) {
        return 0x10000U + ((static_cast<std::uint32_t>(text[last - 1] - 0xD800) << 10U) |
                           static_cast<std::uint32_t>(text[last] - 0xDC00));
    }
    return static_cast<std::uint32_t>(text[last]);
}

bool IsCjkOrFullwidth(const std::uint32_t cp) noexcept {
    return (cp >= 0x1100 && cp <= 0x11FF) || // Hangul Jamo
           (cp >= 0x2E80 && cp <= 0x303F) || // CJK Radicals, Symbols & Punctuation
           (cp >= 0x3040 && cp <= 0x30FF) || // Hiragana, Katakana
           (cp >= 0x3100 && cp <= 0x31FF) || // Bopomofo, Hangul Compatibility Jamo
           (cp >= 0x3200 && cp <= 0x4DBF) || // Enclosed CJK, Extension A
           (cp >= 0x4E00 && cp <= 0x9FFF) || // CJK Unified Ideographs
           (cp >= 0xAC00 && cp <= 0xD7AF) || // Hangul Syllables
           (cp >= 0xF900 && cp <= 0xFAFF) || // CJK Compatibility Ideographs
           (cp >= 0xFE30 && cp <= 0xFE4F) || // CJK Compatibility Forms
           (cp >= 0xFF00 && cp <= 0xFFEF) || // Halfwidth and Fullwidth Forms
           (cp >= 0x20000 && cp <= 0x2FA1F); // CJK Extensions B-F
}

bool IsClosingPunctuation(const std::uint32_t cp) noexcept {
    switch (cp) {
    case L'.':
    case L',':
    case L';':
    case L':':
    case L'!':
    case L'?':
    case L')':
    case L']':
    case L'}':
    case L'%':
        return true;
    default:
        return false;
    }
}

bool IsOpeningPunctuation(const std::uint32_t cp) noexcept {
    switch (cp) {
    case L'(':
    case L'[':
    case L'{':
    case L'$':
        return true;
    default:
        return false;
    }
}

bool NeedsSpaceBetween(const OcrWord& leftWord, const std::wstring_view leftSlice, const OcrWord& rightWord,
                       const std::wstring_view rightSlice) noexcept {
    if (leftSlice.empty() || rightSlice.empty()) { return false; }
    const auto leftCp = LastCodepoint(leftSlice);
    const auto rightCp = FirstCodepoint(rightSlice);
    if (leftCp == L' ' || leftCp == L'\t' || rightCp == L' ' || rightCp == L'\t') { return false; }
    const bool leftCjk = IsCjkOrFullwidth(leftCp);
    const bool rightCjk = IsCjkOrFullwidth(rightCp);
    const LONG height = std::max<LONG>(
        1, std::max(leftWord.bounds.bottom - leftWord.bounds.top, rightWord.bounds.bottom - rightWord.bounds.top));
    const LONG gap = rightWord.bounds.left - leftWord.bounds.right;
    if (leftCjk && rightCjk) {
        // Windows OCR splits every CJK character into a separate word. Keep
        // contiguous characters joined and only preserve large column/space gaps.
        return gap > height * 3 / 5;
    }
    if (leftCjk || rightCjk) {
        // Insert a space between CJK and Latin/digits only when visually spaced.
        return gap > height * 2 / 5;
    }
    if (IsOpeningPunctuation(leftCp) || IsClosingPunctuation(rightCp)) { return gap > height / 3; }
    return true;
}

RECT WordSubRect(const OcrWord& word, const std::size_t fromOffset, const std::size_t toOffset) noexcept {
    if (fromOffset == 0 && toOffset >= word.text.size()) { return word.bounds; }
    const auto boundaries = CodepointBoundaries(word.text);
    const std::size_t totalCodepoints = boundaries.size() > 1 ? boundaries.size() - 1 : 1;
    std::size_t fromIndex = 0;
    std::size_t toIndex = totalCodepoints;
    for (std::size_t index = 0; index < boundaries.size(); ++index) {
        if (boundaries[index] <= fromOffset) { fromIndex = index; }
        if (boundaries[index] >= toOffset) {
            toIndex = index;
            break;
        }
    }
    const LONG width = std::max<LONG>(1, word.bounds.right - word.bounds.left);
    const LONG left = word.bounds.left + static_cast<LONG>(width * fromIndex / totalCodepoints);
    const LONG right = std::max(left + 1, word.bounds.left + static_cast<LONG>(width * toIndex / totalCodepoints));
    return {left, word.bounds.top, std::min(word.bounds.right, right), word.bounds.bottom};
}

std::size_t SnapOffsetInWord(const OcrWord& word, const LONG x) {
    if (word.text.empty()) { return 0; }
    if (x <= word.bounds.left) { return 0; }
    if (x >= word.bounds.right) { return word.text.size(); }
    const auto boundaries = CodepointBoundaries(word.text);
    const std::size_t count = boundaries.size() > 1 ? boundaries.size() - 1 : 1;
    const LONG width = std::max<LONG>(1, word.bounds.right - word.bounds.left);
    const double ratio = static_cast<double>(x - word.bounds.left) / static_cast<double>(width);
    const auto index = std::min<std::size_t>(count, static_cast<std::size_t>(std::lround(ratio * count)));
    return boundaries[index];
}

std::pair<OcrCursor, OcrCursor> Ordered(const OcrRange& range) noexcept {
    if (range.start <= range.end) { return {range.start, range.end}; }
    return {range.end, range.start};
}

std::pair<std::size_t, std::size_t> WordSelectionOffsets(const std::size_t lineIndex, const std::size_t wordIndex,
                                                         const std::size_t wordLength, const OcrCursor& start,
                                                         const OcrCursor& end) noexcept {
    const auto position = std::pair{lineIndex, wordIndex};
    const auto startPos = std::pair{start.line, start.word};
    const auto endPos = std::pair{end.line, end.word};
    if (position < startPos || position > endPos) { return {0, 0}; }
    const std::size_t from = position == startPos ? std::min(start.offset, wordLength) : 0;
    const std::size_t to = position == endPos ? std::min(end.offset, wordLength) : wordLength;
    return from < to ? std::pair{from, to} : std::pair<std::size_t, std::size_t>{0, 0};
}

bool RectContainsWithPadding(const RECT& rect, const POINT point, const int padding) noexcept {
    return point.x >= rect.left - padding && point.x < rect.right + padding && point.y >= rect.top - padding &&
           point.y < rect.bottom + padding;
}

LONG AxisDistance(const LONG value, const LONG low, const LONG high) noexcept {
    if (value < low) { return low - value; }
    if (value >= high) { return value - high + 1; }
    return 0;
}

} // namespace

bool OcrDocument::Empty() const noexcept {
    for (const auto& line : lines) {
        if (!line.words.empty()) { return false; }
    }
    return true;
}

std::wstring OcrDocument::FullText() const {
    std::wstring result;
    for (const auto& line : lines) {
        if (line.words.empty()) { continue; }
        const auto text = JoinOcrLineRange(line.words, 0, 0, line.words.size() - 1, line.words.back().text.size());
        if (text.empty()) { continue; }
        if (!result.empty()) { result += L"\r\n"; }
        result += text;
    }
    return result;
}

std::wstring JoinOcrLineRange(const std::vector<OcrWord>& words, const std::size_t firstWord,
                              const std::size_t firstOffset, const std::size_t lastWord, const std::size_t lastOffset) {
    if (words.empty() || firstWord >= words.size() || lastWord >= words.size() || firstWord > lastWord) { return {}; }
    std::wstring output;
    const OcrWord* previousWord = nullptr;
    std::wstring_view previousSlice;
    for (std::size_t index = firstWord; index <= lastWord; ++index) {
        const auto& word = words[index];
        const std::size_t from = index == firstWord ? std::min(firstOffset, word.text.size()) : 0;
        const std::size_t to = index == lastWord ? std::min(lastOffset, word.text.size()) : word.text.size();
        if (from >= to) { continue; }
        const std::wstring_view slice(word.text.data() + from, to - from);
        if (previousWord && NeedsSpaceBetween(*previousWord, previousSlice, word, slice)) { output.push_back(L' '); }
        output.append(slice);
        previousWord = &word;
        previousSlice = slice;
    }
    return output;
}

void OcrSelection::SetDocument(OcrDocument document) {
    document_ = std::move(document);
    anchor_.reset();
    range_.reset();
    dragging_ = false;
}

void OcrSelection::Clear() noexcept {
    document_ = {};
    anchor_.reset();
    range_.reset();
    dragging_ = false;
}

void OcrSelection::ClearSelection() noexcept {
    anchor_.reset();
    range_.reset();
    dragging_ = false;
}

bool OcrSelection::HasSelection() const noexcept {
    if (!range_) { return false; }
    const auto [start, end] = Ordered(*range_);
    if (start == end) { return false; }
    for (std::size_t lineIndex = start.line; lineIndex <= end.line && lineIndex < document_.lines.size(); ++lineIndex) {
        const auto& words = document_.lines[lineIndex].words;
        for (std::size_t wordIndex = 0; wordIndex < words.size(); ++wordIndex) {
            const auto [from, to] =
                WordSelectionOffsets(lineIndex, wordIndex, words[wordIndex].text.size(), start, end);
            if (from < to) { return true; }
        }
    }
    return false;
}

bool OcrSelection::HitTestWord(const POINT imagePoint, const int padding) const noexcept {
    for (const auto& line : document_.lines) {
        if (!RectContainsWithPadding(line.bounds, imagePoint, padding)) { continue; }
        for (const auto& word : line.words) {
            if (RectContainsWithPadding(word.bounds, imagePoint, padding)) { return true; }
        }
    }
    return false;
}

std::optional<OcrCursor> OcrSelection::NearestCursor(const POINT imagePoint) const noexcept {
    if (document_.Empty()) { return std::nullopt; }
    std::size_t bestLine = document_.lines.size();
    LONG bestVertical = (std::numeric_limits<LONG>::max)();
    LONG bestHorizontal = (std::numeric_limits<LONG>::max)();
    for (std::size_t index = 0; index < document_.lines.size(); ++index) {
        const auto& line = document_.lines[index];
        if (line.words.empty()) { continue; }
        const LONG vertical = AxisDistance(imagePoint.y, line.bounds.top, line.bounds.bottom);
        const LONG horizontal = AxisDistance(imagePoint.x, line.bounds.left, line.bounds.right);
        if (vertical < bestVertical || (vertical == bestVertical && horizontal < bestHorizontal)) {
            bestVertical = vertical;
            bestHorizontal = horizontal;
            bestLine = index;
        }
    }
    if (bestLine >= document_.lines.size()) { return std::nullopt; }
    const auto& words = document_.lines[bestLine].words;
    if (imagePoint.x <= words.front().bounds.left) { return OcrCursor{bestLine, 0, 0}; }
    if (imagePoint.x >= words.back().bounds.right) {
        return OcrCursor{bestLine, words.size() - 1, words.back().text.size()};
    }
    std::size_t bestWord = 0;
    LONG bestWordDist = (std::numeric_limits<LONG>::max)();
    for (std::size_t index = 0; index < words.size(); ++index) {
        const LONG dist = AxisDistance(imagePoint.x, words[index].bounds.left, words[index].bounds.right);
        if (dist < bestWordDist) {
            bestWordDist = dist;
            bestWord = index;
        }
    }
    return OcrCursor{bestLine, bestWord, SnapOffsetInWord(words[bestWord], imagePoint.x)};
}

bool OcrSelection::BeginDrag(const POINT imagePoint) {
    const auto cursor = NearestCursor(imagePoint);
    if (!cursor) {
        ClearSelection();
        return false;
    }
    anchor_ = *cursor;
    range_ = OcrRange{*cursor, *cursor};
    dragging_ = true;
    return true;
}

bool OcrSelection::UpdateDrag(const POINT imagePoint) {
    if (!dragging_ || !anchor_) { return false; }
    const auto cursor = NearestCursor(imagePoint);
    if (!cursor) { return false; }
    const OcrRange next{*anchor_, *cursor};
    if (range_ && range_->start == next.start && range_->end == next.end) { return false; }
    range_ = next;
    return true;
}

void OcrSelection::EndDrag() noexcept {
    dragging_ = false;
    if (!HasSelection()) { range_.reset(); }
}

bool OcrSelection::SelectWordOrLineAt(const POINT imagePoint) {
    dragging_ = false;
    anchor_.reset();
    for (std::size_t lineIndex = 0; lineIndex < document_.lines.size(); ++lineIndex) {
        const auto& line = document_.lines[lineIndex];
        if (!RectContainsWithPadding(line.bounds, imagePoint, 6)) { continue; }
        for (std::size_t wordIndex = 0; wordIndex < line.words.size(); ++wordIndex) {
            const auto& word = line.words[wordIndex];
            if (!RectContainsWithPadding(word.bounds, imagePoint, 4)) { continue; }
            const auto boundaries = CodepointBoundaries(word.text);
            const std::size_t codepoints = boundaries.size() > 1 ? boundaries.size() - 1 : 0;
            const OcrRange wordRange{{lineIndex, wordIndex, 0}, {lineIndex, wordIndex, word.text.size()}};
            const bool alreadyWordSelected = range_ && Ordered(*range_) == std::pair{wordRange.start, wordRange.end};
            if (codepoints > 1 && !alreadyWordSelected) {
                range_ = wordRange;
                return true;
            }
            range_ = OcrRange{{lineIndex, 0, 0}, {lineIndex, line.words.size() - 1, line.words.back().text.size()}};
            return true;
        }
    }
    return SelectLineAt(imagePoint);
}

bool OcrSelection::SelectLineAt(const POINT imagePoint) {
    dragging_ = false;
    anchor_.reset();
    const auto cursor = NearestCursor(imagePoint);
    if (!cursor || cursor->line >= document_.lines.size()) { return false; }
    const auto& line = document_.lines[cursor->line];
    if (line.words.empty()) { return false; }
    range_ = OcrRange{{cursor->line, 0, 0}, {cursor->line, line.words.size() - 1, line.words.back().text.size()}};
    return true;
}

bool OcrSelection::SelectAll() {
    dragging_ = false;
    anchor_.reset();
    if (document_.Empty()) { return false; }
    std::size_t firstLine = 0;
    while (firstLine < document_.lines.size() && document_.lines[firstLine].words.empty()) { ++firstLine; }
    std::size_t lastLine = document_.lines.size() - 1;
    while (lastLine > firstLine && document_.lines[lastLine].words.empty()) { --lastLine; }
    const auto& lastWords = document_.lines[lastLine].words;
    range_ = OcrRange{{firstLine, 0, 0}, {lastLine, lastWords.size() - 1, lastWords.back().text.size()}};
    return true;
}

std::wstring OcrSelection::SelectedText() const {
    if (!range_) { return {}; }
    const auto [start, end] = Ordered(*range_);
    if (start == end) { return {}; }
    std::wstring result;
    for (std::size_t lineIndex = start.line; lineIndex <= end.line && lineIndex < document_.lines.size(); ++lineIndex) {
        const auto& words = document_.lines[lineIndex].words;
        if (words.empty()) { continue; }
        const std::size_t firstWord = lineIndex == start.line ? start.word : 0;
        const std::size_t firstOffset = lineIndex == start.line ? start.offset : 0;
        const std::size_t lastWord = lineIndex == end.line ? end.word : words.size() - 1;
        const std::size_t lastOffset = lineIndex == end.line ? end.offset : words.back().text.size();
        const auto lineText = JoinOcrLineRange(words, firstWord, firstOffset, lastWord, lastOffset);
        if (lineText.empty()) { continue; }
        if (!result.empty()) { result += L"\r\n"; }
        result += lineText;
    }
    return result;
}

std::wstring OcrSelection::CopyableText() const {
    const auto selected = SelectedText();
    return selected.empty() ? document_.FullText() : selected;
}

std::vector<RECT> OcrSelection::SelectedRects() const {
    std::vector<RECT> rects;
    if (!range_) { return rects; }
    const auto [start, end] = Ordered(*range_);
    if (start == end) { return rects; }
    for (std::size_t lineIndex = start.line; lineIndex <= end.line && lineIndex < document_.lines.size(); ++lineIndex) {
        const auto& words = document_.lines[lineIndex].words;
        std::optional<RECT> merged;
        for (std::size_t wordIndex = 0; wordIndex < words.size(); ++wordIndex) {
            const auto& word = words[wordIndex];
            const auto [from, to] = WordSelectionOffsets(lineIndex, wordIndex, word.text.size(), start, end);
            if (from >= to) { continue; }
            const RECT part = WordSubRect(word, from, to);
            if (!merged) {
                merged = part;
            } else {
                const LONG lineHeight = std::max<LONG>(1, merged->bottom - merged->top);
                if (part.left <= merged->right + lineHeight) {
                    UnionRect(&*merged, &*merged, &part);
                } else {
                    rects.push_back(*merged);
                    merged = part;
                }
            }
        }
        if (merged) { rects.push_back(*merged); }
    }
    return rects;
}

RECT MapImageRectToDisplay(const RECT imageRect, const SIZE imageSize, const RECT displayBounds) noexcept {
    if (imageSize.cx <= 0 || imageSize.cy <= 0) { return {}; }
    const LONG displayWidth = displayBounds.right - displayBounds.left;
    const LONG displayHeight = displayBounds.bottom - displayBounds.top;
    if (displayWidth <= 0 || displayHeight <= 0) { return {}; }
    const auto mapX = [&](const LONG x) {
        return displayBounds.left + static_cast<LONG>(static_cast<std::int64_t>(x) * displayWidth / imageSize.cx);
    };
    const auto mapY = [&](const LONG y) {
        return displayBounds.top + static_cast<LONG>(static_cast<std::int64_t>(y) * displayHeight / imageSize.cy);
    };
    const LONG left = std::clamp(mapX(imageRect.left), displayBounds.left, displayBounds.right);
    const LONG top = std::clamp(mapY(imageRect.top), displayBounds.top, displayBounds.bottom);
    const LONG right = std::clamp(std::max(left + 1, mapX(imageRect.right)), left, displayBounds.right);
    const LONG bottom = std::clamp(std::max(top + 1, mapY(imageRect.bottom)), top, displayBounds.bottom);
    return {left, top, right, bottom};
}

POINT MapDisplayPointToImage(const POINT displayPoint, const RECT displayBounds, const SIZE imageSize) noexcept {
    if (imageSize.cx <= 0 || imageSize.cy <= 0) { return {}; }
    const LONG displayWidth = std::max<LONG>(1, displayBounds.right - displayBounds.left);
    const LONG displayHeight = std::max<LONG>(1, displayBounds.bottom - displayBounds.top);
    const std::int64_t clampedX = std::clamp<std::int64_t>(displayPoint.x - displayBounds.left, 0, displayWidth);
    const std::int64_t clampedY = std::clamp<std::int64_t>(displayPoint.y - displayBounds.top, 0, displayHeight);
    return {static_cast<LONG>(clampedX * imageSize.cx / displayWidth),
            static_cast<LONG>(clampedY * imageSize.cy / displayHeight)};
}

} // namespace vispick
