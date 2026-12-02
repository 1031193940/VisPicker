#include <doctest/doctest.h>

#include "imaging/Bitmap.h"
#include "ocr/OcrEngine.h"
#include "ocr/OcrSelection.h"
#include "platform/Gdi.h"

#include <algorithm>
#include <cwctype>
#include <string>

namespace {

vispick::OcrDocument MakeSampleDocument() {
    vispick::OcrDocument doc;
    doc.imageWidth = 400;
    doc.imageHeight = 120;

    vispick::OcrLine line0;
    line0.words = {{L"Hello", {10, 10, 70, 30}}, {L"VisPick", {82, 10, 166, 30}}, {L"2026", {178, 10, 226, 30}}};
    line0.bounds = {10, 10, 226, 30};

    vispick::OcrLine line1;
    line1.words = {{L"你", {10, 50, 30, 70}}, {L"好", {31, 50, 51, 70}},   {L"截", {52, 50, 72, 70}},
                   {L"图", {73, 50, 93, 70}}, {L"工", {120, 50, 140, 70}}, {L"具", {141, 50, 161, 70}}};
    line1.bounds = {10, 50, 161, 70};

    doc.lines.push_back(std::move(line0));
    doc.lines.push_back(std::move(line1));
    return doc;
}

vispick::Bitmap RenderTextBitmap(const int width, const int height, const wchar_t* text, const int fontHeight) {
    vispick::DibSection canvas(width, height);
    const HDC dc = canvas.DeviceContext();
    const RECT area{0, 0, width, height};
    SetDCBrushColor(dc, RGB(255, 255, 255));
    FillRect(dc, &area, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    const vispick::UniqueGdiObject<HFONT> font(CreateFontW(-fontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                                           ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Arial"));
    REQUIRE(font.Get() != nullptr);
    const vispick::SelectObjectGuard guard(dc, font.Get());
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(0, 0, 0));
    RECT textRect = area;
    DrawTextW(dc, text, -1, &textRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    GdiFlush();
    vispick::Bitmap bitmap(width, height);
    for (int row = 0; row < height; ++row) {
        const auto* src = canvas.Pixels().data() + static_cast<std::size_t>(row) * width;
        auto* dst = bitmap.Row(row);
        for (int col = 0; col < width; ++col) { dst[col] = src[col] | 0xFF000000U; }
    }
    return bitmap;
}

std::wstring UpperAscii(std::wstring value) {
    for (wchar_t& ch : value) { ch = static_cast<wchar_t>(std::towupper(ch)); }
    return value;
}

} // namespace

TEST_CASE("OCR text joining removes spurious CJK spaces while preserving Latin spacing and large gaps") {
    const auto doc = MakeSampleDocument();
    CHECK_FALSE(doc.Empty());
    // "你"+"好"+"截"+"图" are contiguous (gap 1px <= 12px), while "图"->"工" has a 27px gap (> 12px).
    CHECK(doc.FullText() == L"Hello VisPick 2026\r\n你好截图 工具");
}

TEST_CASE("OCR drag selection supports sub-word slicing, reverse multi-line drag, double-click and select-all") {
    vispick::OcrSelection selection;
    selection.SetDocument(MakeSampleDocument());

    CHECK(selection.HasText());
    CHECK_FALSE(selection.HasSelection());
    CHECK(selection.CopyableText() == L"Hello VisPick 2026\r\n你好截图 工具");

    // Drag across the second half of "VisPick" through "2026" on line 0.
    CHECK(selection.BeginDrag({118, 20}));
    CHECK(selection.UpdateDrag({226, 20}));
    selection.EndDrag();
    CHECK(selection.HasSelection());
    CHECK(selection.SelectedText() == L"Pick 2026");
    const auto rects = selection.SelectedRects();
    REQUIRE(rects.size() == 1);
    CHECK(rects.front().left >= 110);
    CHECK(rects.front().right == 226);

    // Reverse drag from line 1 back into line 0.
    CHECK(selection.BeginDrag({72, 60}));
    CHECK(selection.UpdateDrag({82, 20}));
    selection.EndDrag();
    CHECK(selection.SelectedText() == L"VisPick 2026\r\n你好截");
    CHECK(selection.SelectedRects().size() == 2);

    // Double-click on a multi-character Latin word selects the word first, then the line.
    CHECK(selection.SelectWordOrLineAt({120, 20}));
    CHECK(selection.SelectedText() == L"VisPick");
    CHECK(selection.SelectWordOrLineAt({120, 20}));
    CHECK(selection.SelectedText() == L"Hello VisPick 2026");

    // Double-click on a single-character CJK word selects the entire line.
    CHECK(selection.SelectWordOrLineAt({40, 60}));
    CHECK(selection.SelectedText() == L"你好截图 工具");

    // Select all and clear selection.
    CHECK(selection.SelectAll());
    CHECK(selection.SelectedText() == L"Hello VisPick 2026\r\n你好截图 工具");
    selection.ClearSelection();
    CHECK_FALSE(selection.HasSelection());
    CHECK(selection.SelectedText().empty());
}

TEST_CASE("OCR display coordinate mapping handles offset and scaled pin rectangles") {
    const RECT display{100, 50, 500, 250}; // 400x200 display for a 200x100 image (2x scale).
    const SIZE image{200, 100};
    const RECT mapped = vispick::MapImageRectToDisplay({20, 10, 60, 30}, image, display);
    CHECK(mapped.left == 140);
    CHECK(mapped.top == 70);
    CHECK(mapped.right == 220);
    CHECK(mapped.bottom == 110);

    const POINT roundTrip = vispick::MapDisplayPointToImage({180, 90}, display, image);
    CHECK(roundTrip.x == 40);
    CHECK(roundTrip.y == 20);
}

TEST_CASE("Dynamic Windows OCR recognizes rendered text and respects cancellation when available") {
    const auto empty = vispick::RecognizeText({});
    CHECK(empty.status == vispick::OcrStatus::Ok);
    CHECK(empty.document.Empty());

    if (!vispick::OcrAvailable()) {
        MESSAGE("Windows OCR unavailable on this system; skipping live recognition assertion.");
        return;
    }

    const auto image = RenderTextBitmap(480, 100, L"VISPICK OCR 2026", 42);
    const auto response = vispick::RecognizeText(image.View());
    REQUIRE(response.status == vispick::OcrStatus::Ok);
    REQUIRE_FALSE(response.document.Empty());
    const auto recognized = UpperAscii(response.document.FullText());
    CAPTURE(recognized);
    CHECK(recognized.find(L"VISPICK") != std::wstring::npos);
    CHECK(recognized.find(L"2026") != std::wstring::npos);
    for (const auto& line : response.document.lines) {
        for (const auto& word : line.words) {
            CHECK(word.bounds.left >= 0);
            CHECK(word.bounds.top >= 0);
            CHECK(word.bounds.right <= image.Width());
            CHECK(word.bounds.bottom <= image.Height());
            CHECK(word.bounds.left < word.bounds.right);
            CHECK(word.bounds.top < word.bounds.bottom);
        }
    }

    // Tiny single-line snippet (< 64px height) verifies padding and coordinate mapping.
    const auto snippet = RenderTextBitmap(320, 36, L"HELLO 2026", 24);
    const auto snippetResult = vispick::RecognizeText(snippet.View());
    REQUIRE(snippetResult.status == vispick::OcrStatus::Ok);
    for (const auto& line : snippetResult.document.lines) {
        for (const auto& word : line.words) {
            CHECK(word.bounds.left >= 0);
            CHECK(word.bounds.top >= 0);
            CHECK(word.bounds.right <= snippet.Width());
            CHECK(word.bounds.bottom <= snippet.Height());
        }
    }

    // Pre-signalled cancel event must cancel immediately without hanging.
    const HANDLE cancelEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    REQUIRE(cancelEvent != nullptr);
    const auto cancelled = vispick::RecognizeText(image.View(), cancelEvent);
    CloseHandle(cancelEvent);
    CHECK(cancelled.status == vispick::OcrStatus::Cancelled);
}
