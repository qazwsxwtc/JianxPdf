// 批注的端到端测试：新建各类批注 → 渲染回来逐像素检查 → 列举 → 修改 → 删除。
// 覆盖 11 种类型（高亮 / 下划线 / 删除线 / 波浪线 / 便签 / 文本框 / 手绘 /
// 矩形 / 圆形 / 线条 / 印章），以及按 id 修改颜色、位置和删除后确实消失。
// 只在启用 MuPDF 的构建里编（见 tests/CMakeLists.txt）。

#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include "jianxpdf/config.hpp"
#include "jianxpdf/i18n.hpp"
#include "jianxpdf/pdf_backend.hpp"

namespace fs = std::filesystem;
using namespace pw;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& what) {
    std::cout << (cond ? "  [ok]   " : "  [FAIL] ") << what << "\n";
    if (!cond) ++g_failures;
}

struct Rgb {
    int r = 255;
    int g = 255;
    int b = 255;
    int a = 255;
};

Rgb pixelAt(const RasterImage& image, int x, int y) {
    if (x < 0 || y < 0 || x >= image.width || y >= image.height) return Rgb{};
    const std::size_t i = (static_cast<std::size_t>(y) * image.width + x) * 4u;
    return Rgb{image.rgba[i], image.rgba[i + 1], image.rgba[i + 2], image.rgba[i + 3]};
}

std::string describe(const Rgb& c) {
    return "rgb(" + std::to_string(c.r) + "," + std::to_string(c.g) + "," + std::to_string(c.b) +
           ")";
}

bool isReddish(const Rgb& c) { return c.r > 150 && c.g < 130 && c.b < 130; }
bool isGreenish(const Rgb& c) { return c.g > 130 && c.r < 130 && c.b < 130; }
bool isYellowish(const Rgb& c) { return c.r > 170 && c.g > 150 && c.b < 170; }
bool isWhitish(const Rgb& c) { return c.r > 235 && c.g > 235 && c.b > 235; }

// 描边落在半像素上会被抗锯齿摊薄到相邻两三列，单点采样太脆；
// 这里在半径 r 的邻域里找有没有满足条件的像素。
bool nearAny(const RasterImage& image, int x, int y, int r, bool (*test)(const Rgb&)) {
    for (int dy = -r; dy <= r; ++dy) {
        for (int dx = -r; dx <= r; ++dx) {
            if (test(pixelAt(image, x + dx, y + dy))) return true;
        }
    }
    return false;
}

// 一盒像素里最暗的那个（文本框 / 印章的文字检测）
int darkestLuma(const RasterImage& image, int x0, int y0, int x1, int y1) {
    int best = 255;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const Rgb c = pixelAt(image, x, y);
            const int luma = (c.r * 299 + c.g * 587 + c.b * 114) / 1000;
            if (luma < best) best = luma;
        }
    }
    return best;
}

bool makeRedPng(fz_context* ctx, const fs::path& path, int w, int h) {
    fz_pixmap* pix = nullptr;
    bool ok = true;
    fz_try(ctx) {
        pix = fz_new_pixmap(ctx, fz_device_rgb(ctx), w, h, nullptr, 0);
        fz_clear_pixmap_with_value(ctx, pix, 0xFF);
        unsigned char* samples = fz_pixmap_samples(ctx, pix);
        const int n = fz_pixmap_components(ctx, pix);
        for (int i = 0; i < w * h; ++i) {
            samples[i * n + 0] = 220;
            samples[i * n + 1] = 20;
            samples[i * n + 2] = 20;
        }
        fz_save_pixmap_as_png(ctx, pix, path.string().c_str());
    }
    fz_catch(ctx) {
        std::cout << "  生成测试 PNG 失败: " << fz_caught_message(ctx) << "\n";
        ok = false;
    }
    if (pix != nullptr) fz_drop_pixmap(ctx, pix);
    return ok;
}

RectD rectOf(double x0, double y0, double x1, double y1) {
    RectD r;
    r.x0 = x0;
    r.y0 = y0;
    r.x1 = x1;
    r.y1 = y1;
    return r;
}

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

// 模拟“别的软件写的批注”：把 /AP 外观流整条删掉再存盘。
// 这类 PDF 在 MuPDF 里 pdf_process_annot 会直接跳过，正好用来验证渲染前的补外观。
bool stripAnnotationAppearance(fz_context* ctx, const fs::path& in, const fs::path& out, int id) {
    pdf_document* doc = nullptr;
    bool ok = true;
    fz_try(ctx) {
        doc = pdf_open_document(ctx, in.string().c_str());
        const int pages = pdf_count_pages(ctx, doc);
        for (int i = 0; i < pages; ++i) {
            pdf_page* page = pdf_load_page(ctx, doc, i);
            for (pdf_annot* a = pdf_first_annot(ctx, page); a != nullptr;
                 a = pdf_next_annot(ctx, a)) {
                if (pdf_to_num(ctx, pdf_annot_obj(ctx, a)) != id) continue;
                pdf_dict_del(ctx, pdf_annot_obj(ctx, a), PDF_NAME(AP));
            }
            pdf_drop_page(ctx, page);
        }
        pdf_save_document(ctx, doc, out.string().c_str(), &pdf_default_write_options);
    }
    fz_catch(ctx) {
        std::cout << "  去外观流失败: " << fz_caught_message(ctx) << "\n";
        ok = false;
    }
    if (doc != nullptr) pdf_drop_document(ctx, doc);
    return ok;
}

}  // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / "jianxpdf_annot_test";
    std::error_code ec;
    fs::create_directories(dir, ec);

    Config config;
    auto backend = makePdfBackend(config);
    check(backend != nullptr && backend->available(), "PDF 后端可用");
    if (backend == nullptr || !backend->available()) return 1;

    const fs::path blank = dir / "blank.pdf";
    std::vector<PageRef> pages(1);
    check(backend->assemble(pages, blank).ok(), "生成空白 A4");

    const fs::path png = dir / "seal.png";
    {
        fz_context* mctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
        check(mctx != nullptr && makeRedPng(mctx, png, 80, 40), "写出 80×40 红色印章图");
        if (mctx != nullptr) fz_drop_context(mctx);
    }

    auto renderPage = [&](const fs::path& pdf, RasterImage* out) -> bool {
        auto doc = backend->open(pdf);
        if (!doc.ok()) {
            std::cout << "  打开失败: " << doc.status().toString() << "\n";
            return false;
        }
        return doc.value()->renderPage(0, 1.0f, out).ok();
    };

    // ---- 1. 新建 11 种批注 ----
    std::vector<AnnotSpec> specs;

    AnnotSpec square;
    square.kind = AnnotKind::Square;
    square.page = 0;
    square.rect = rectOf(100, 100, 200, 150);
    square.colorHex = "#E03131";
    square.borderWidth = 2.0;
    specs.push_back(square);

    AnnotSpec circle;
    circle.kind = AnnotKind::Circle;
    circle.page = 0;
    circle.rect = rectOf(100, 300, 200, 400);
    circle.colorHex = "#E03131";
    specs.push_back(circle);

    AnnotSpec line;
    line.kind = AnnotKind::Line;
    line.page = 0;
    line.rect = rectOf(300, 100, 400, 200);
    line.colorHex = "#E03131";
    line.borderWidth = 2.0;
    specs.push_back(line);

    AnnotSpec stamp;
    stamp.kind = AnnotKind::Stamp;
    stamp.page = 0;
    stamp.rect = rectOf(300, 300, 450, 360);
    stamp.stampName = "已批准";
    stamp.colorHex = "#E03131";
    specs.push_back(stamp);

    AnnotSpec freeText;
    freeText.kind = AnnotKind::FreeText;
    freeText.page = 0;
    freeText.rect = rectOf(100, 500, 260, 560);
    freeText.text = "测试文字 Test";
    specs.push_back(freeText);

    AnnotSpec ink;
    ink.kind = AnnotKind::Ink;
    ink.page = 0;
    ink.rect = rectOf(300, 500, 400, 540);
    ink.colorHex = "#E03131";
    ink.borderWidth = 2.0;
    ink.inkPaths.push_back({PointD{300, 520}, PointD{350, 500}, PointD{400, 520}});
    specs.push_back(ink);

    AnnotSpec highlight;
    highlight.kind = AnnotKind::Highlight;
    highlight.page = 0;
    highlight.rect = rectOf(100, 600, 250, 620);
    highlight.opacity = 0.55;
    specs.push_back(highlight);

    AnnotSpec underline;
    underline.kind = AnnotKind::Underline;
    underline.page = 0;
    underline.rect = rectOf(100, 640, 250, 660);
    specs.push_back(underline);

    AnnotSpec strike;
    strike.kind = AnnotKind::StrikeOut;
    strike.page = 0;
    strike.rect = rectOf(100, 680, 250, 700);
    specs.push_back(strike);

    AnnotSpec squiggly;
    squiggly.kind = AnnotKind::Squiggly;
    squiggly.page = 0;
    squiggly.rect = rectOf(100, 720, 250, 740);
    specs.push_back(squiggly);

    AnnotSpec note;
    note.kind = AnnotKind::Note;
    note.page = 0;
    note.rect = rectOf(520, 100, 545, 125);
    note.text = "这是一条便签";
    specs.push_back(note);

    const fs::path all = dir / "all.pdf";
    Status st = backend->annotate(blank, all, specs);
    check(st.ok(), "新建 11 种批注: " + st.toString());

    // 单独一条矩形：确认几何落位（后面整页断言也依赖它）
    {
        const fs::path one = dir / "one-square.pdf";
        AnnotSpec s;
        s.kind = AnnotKind::Square;
        s.rect = rectOf(100, 100, 200, 150);
        s.colorHex = "#E03131";
        s.borderWidth = 2.0;
        Status oneSt = backend->annotate(blank, one, {s});
        check(oneSt.ok(), "单独新建一条矩形: " + oneSt.toString());
    }

    RasterImage raster;
    check(renderPage(all, &raster), "渲染批注结果页");
    check(raster.width == 595 && raster.height == 842,
          "A4 页面按 1pt=1px 渲染（实际 " + std::to_string(raster.width) + "×" +
              std::to_string(raster.height) + "）");

    // 矩形：左边框、上边框在红，中心还是白的
    check(nearAny(raster, 100, 125, 3, isReddish), "矩形左边框是红的 " +
                                                    describe(pixelAt(raster, 100, 125)));
    check(nearAny(raster, 150, 100, 3, isReddish), "矩形上边框是红的 " +
                                                    describe(pixelAt(raster, 150, 100)));
    check(isWhitish(pixelAt(raster, 150, 125)), "矩形内部不填充 " +
                                                    describe(pixelAt(raster, 150, 125)));
    check(isWhitish(pixelAt(raster, 250, 125)), "矩形外部保持白纸");

    // 圆形：椭圆上下左右四个切点有颜色，四角没有
    check(nearAny(raster, 150, 300, 4, isReddish), "圆形上切点在红 " +
                                                    describe(pixelAt(raster, 150, 300)));
    check(nearAny(raster, 100, 350, 4, isReddish), "圆形左切点在红 " +
                                                    describe(pixelAt(raster, 100, 350)));
    check(isWhitish(pixelAt(raster, 108, 308)), "圆形左上角是空的 " +
                                                    describe(pixelAt(raster, 108, 308)));

    // 线条：对角线中点被画到
    check(nearAny(raster, 350, 150, 4, isReddish), "线条中点有颜色 " +
                                                    describe(pixelAt(raster, 350, 150)));
    check(isWhitish(pixelAt(raster, 310, 190)), "线条旁边没有多画 " +
                                                    describe(pixelAt(raster, 310, 190)));

    // 印章：外框在红，章面有深色字
    check(nearAny(raster, 300, 330, 5, isReddish), "印章左边框是红的 " +
                                                    describe(pixelAt(raster, 300, 330)));
    check(darkestLuma(raster, 330, 310, 420, 350) < 200, "印章章面有文字");

    // 文本框：框内有深色文字
    check(darkestLuma(raster, 105, 505, 255, 555) < 120, "文本框里有深色文字");

    // 手绘：折线经过中点
    check(isReddish(pixelAt(raster, 350, 500)), "手绘折线顶点有颜色 " +
                                                    describe(pixelAt(raster, 350, 500)));

    // 高亮：半透明黄，覆盖区不是白纸
    const Rgb hl = pixelAt(raster, 170, 610);
    check(isYellowish(hl), "高亮是半透明黄 " + describe(hl));

    // ---- 2. 列举 ----
    auto listed = backend->listAnnotations(all);
    check(listed.ok(), "列举批注: " + listed.status().toString());
    if (listed.ok()) {
        const auto& list = listed.value();
        check(list.size() == 11, "列出 11 条批注（实际 " + std::to_string(list.size()) + "）");
        int squares = 0;
        int stamps = 0;
        int notes = 0;
        bool idsOk = true;
        for (const AnnotInfo& info : list) {
            if (info.kind == AnnotKind::Square) {
                ++squares;
                check(near(info.rect.x0, 100, 3) && near(info.rect.y0, 100, 3) &&
                          near(info.rect.x1, 200, 3) && near(info.rect.y1, 150, 3),
                      "矩形坐标读回来一致（" + std::to_string(info.rect.x0) + "," +
                          std::to_string(info.rect.y0) + "）");
                check(info.colorHex == "#E03131", "矩形颜色读回来是 #E03131（实际 " +
                                                      info.colorHex + "）");
            }
            if (info.kind == AnnotKind::Stamp) ++stamps;
            if (info.kind == AnnotKind::Note) ++notes;
            if (info.id <= 0) idsOk = false;
        }
        check(squares == 1, "列举里有一条矩形");
        check(stamps == 1, "列举里有一条印章");
        check(notes == 1, "列举里有一条便签");
        check(idsOk, "每条批注都有非零 id（对象号）");
    }

    // ---- 3. 修改：矩形改位置 + 改绿色 ----
    int squareId = 0;
    if (listed.ok()) {
        for (const AnnotInfo& info : listed.value()) {
            if (info.kind == AnnotKind::Square) squareId = info.id;
        }
    }
    check(squareId > 0, "拿到矩形的 id");

    const fs::path edited = dir / "edited.pdf";
    AnnotEdit edit;
    edit.id = squareId;
    edit.rectSet = true;
    edit.rect = rectOf(120, 200, 260, 260);
    edit.colorSet = true;
    edit.colorHex = "#00A000";
    edit.borderWidthSet = true;
    edit.borderWidth = 3.0;
    st = backend->updateAnnotations(all, edited, {edit});
    check(st.ok(), "修改矩形位置与颜色: " + st.toString());

    RasterImage editedRaster;
    check(renderPage(edited, &editedRaster), "渲染修改后的页面");
    check(isGreenish(pixelAt(editedRaster, 120, 230)),
          "矩形左边框变成绿色 " + describe(pixelAt(editedRaster, 120, 230)));
    check(isWhitish(pixelAt(editedRaster, 100, 125)),
          "矩形原位置已经空出来 " + describe(pixelAt(editedRaster, 100, 125)));

    auto listed2 = backend->listAnnotations(edited);
    check(listed2.ok() && listed2.value().size() == 11, "修改后仍然是 11 条批注");
    if (listed2.ok()) {
        for (const AnnotInfo& info : listed2.value()) {
            if (info.id != squareId) continue;
            check(info.colorHex == "#00A000", "读回来的颜色是绿色（实际 " + info.colorHex + "）");
            check(near(info.rect.x0, 120, 3) && near(info.rect.y1, 260, 3),
                  "读回来的位置已更新");
        }
    }

    // ---- 4. 修改纹理（文本框改字）----
    int freeTextId = 0;
    if (listed.ok()) {
        for (const AnnotInfo& info : listed.value()) {
            if (info.kind == AnnotKind::FreeText) freeTextId = info.id;
        }
    }
    AnnotEdit textEdit;
    textEdit.id = freeTextId;
    textEdit.textSet = true;
    textEdit.text = "改过的文字";
    const fs::path textEdited = dir / "text-edited.pdf";
    st = backend->updateAnnotations(edited, textEdited, {textEdit});
    check(st.ok(), "修改文本框内容: " + st.toString());
    if (listed.ok()) {
        auto textList = backend->listAnnotations(textEdited);
        if (textList.ok()) {
            for (const AnnotInfo& info : textList.value()) {
                if (info.id == freeTextId) check(info.text == "改过的文字", "文本框内容已更新");
            }
        }
    }

    // ---- 4b. 标记类批注也要能改内容/颜色/透明度 ----
    int highlightId = 0;
    if (listed.ok()) {
        for (const AnnotInfo& info : listed.value()) {
            if (info.kind == AnnotKind::Highlight) highlightId = info.id;
        }
    }
    check(highlightId > 0, "拿到高亮的 id");
    AnnotEdit hlEdit;
    hlEdit.id = highlightId;
    hlEdit.textSet = true;
    hlEdit.text = "高亮备注";
    hlEdit.colorSet = true;
    hlEdit.colorHex = "#00A000";
    hlEdit.opacitySet = true;
    hlEdit.opacity = 0.5;
    const fs::path hlEdited = dir / "highlight-edited.pdf";
    st = backend->updateAnnotations(textEdited, hlEdited, {hlEdit});
    check(st.ok(), "修改高亮的内容/颜色/透明度: " + st.toString());
    {
        auto hlListed = backend->listAnnotations(hlEdited);
        bool found = false;
        if (hlListed.ok()) {
            for (const AnnotInfo& info : hlListed.value()) {
                if (info.id != highlightId) continue;
                found = true;
                check(info.text == "高亮备注", "高亮内容已更新（实际 " + info.text + "）");
                check(info.colorHex == "#00A000", "高亮颜色已更新（实际 " + info.colorHex + "）");
                check(near(info.opacity, 0.5, 0.02),
                      "高亮透明度已更新（实际 " + std::to_string(info.opacity) + "）");
            }
        }
        check(found, "高亮仍在列表里");
    }
    {
        RasterImage hlRaster;
        check(renderPage(hlEdited, &hlRaster), "渲染修改后的高亮");
        check(nearAny(hlRaster, 170, 610, 5, isGreenish),
              "高亮按新颜色/透明度画出来了 " + describe(pixelAt(hlRaster, 170, 610)));
    }

    // ---- 4c. 没有 /AP 外观流的外部批注：仍要能列出、能渲染 ----
    {
        auto oneListed = backend->listAnnotations(dir / "one-square.pdf");
        int oneId = 0;
        if (oneListed.ok() && !oneListed.value().empty()) oneId = oneListed.value().front().id;
        const fs::path noAp = dir / "no-ap.pdf";
        bool stripped = false;
        if (oneId > 0) {
            fz_context* mctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
            if (mctx != nullptr) {
                stripped = stripAnnotationAppearance(mctx, dir / "one-square.pdf", noAp, oneId);
                fz_drop_context(mctx);
            }
        }
        check(stripped, "去掉矩形的 /AP 外观流");
        auto noApList = backend->listAnnotations(noAp);
        check(noApList.ok() && noApList.value().size() == 1,
              "没有 /AP 的批注也能列出来（实际 " +
                  std::to_string(noApList.ok() ? noApList.value().size() : -1) + "）");
        if (noApList.ok() && !noApList.value().empty()) {
            const AnnotInfo& info = noApList.value().front();
            check(info.kind == AnnotKind::Square, "读回来的类型还是矩形");
            check(near(info.rect.x0, 100, 3) && near(info.rect.y1, 150, 3),
                  "读回来的位置正确");
            check(info.colorHex == "#E03131", "读回来的颜色正确（实际 " + info.colorHex + "）");
        }
        RasterImage noApRaster;
        check(renderPage(noAp, &noApRaster), "渲染没有外观流的批注");
        check(nearAny(noApRaster, 100, 125, 3, isReddish),
              "没有 /AP 的矩形仍然画出来了 " + describe(pixelAt(noApRaster, 100, 125)));

        // 没有 /AP 的批注也要能改属性：改完应重新生成外观并落盘
        if (noApList.ok() && !noApList.value().empty()) {
            AnnotEdit noApEdit;
            noApEdit.id = noApList.value().front().id;
            noApEdit.colorSet = true;
            noApEdit.colorHex = "#00A000";
            const fs::path noApGreen = dir / "no-ap-green.pdf";
            st = backend->updateAnnotations(noAp, noApGreen, {noApEdit});
            check(st.ok(), "修改没有 /AP 的批注颜色: " + st.toString());
            RasterImage noApGreenRaster;
            check(renderPage(noApGreen, &noApGreenRaster), "渲染改色后的批注");
            check(nearAny(noApGreenRaster, 100, 125, 3, isGreenish),
                  "没有 /AP 的批注改色后生效 " +
                      describe(pixelAt(noApGreenRaster, 100, 125)));
        }
    }

    // ---- 5. 删除：矩形和便签 ----
    int noteId = 0;
    if (listed.ok()) {
        for (const AnnotInfo& info : listed.value()) {
            if (info.kind == AnnotKind::Note) noteId = info.id;
        }
    }
    check(noteId > 0, "拿到便签的 id");
    const fs::path deleted = dir / "deleted.pdf";
    st = backend->deleteAnnotations(textEdited, deleted, {squareId, noteId});
    check(st.ok(), "删除矩形与便签: " + st.toString());

    auto listed3 = backend->listAnnotations(deleted);
    check(listed3.ok() && listed3.value().size() == 9,
          "删除两条后剩 9 条（实际 " +
              std::to_string(listed3.ok() ? listed3.value().size() : -1) + "）");
    if (listed3.ok()) {
        bool hasSquare = false;
        bool hasNote = false;
        for (const AnnotInfo& info : listed3.value()) {
            if (info.id == squareId) hasSquare = true;
            if (info.id == noteId) hasNote = true;
        }
        check(!hasSquare && !hasNote, "删掉的批注不再出现在列表里");
    }
    RasterImage deletedRaster;
    check(renderPage(deleted, &deletedRaster), "渲染删除后的页面");
    check(isWhitish(pixelAt(deletedRaster, 120, 230)), "删除后矩形位置恢复白纸 " +
                                                           describe(pixelAt(deletedRaster, 120, 230)));

    // ---- 6. 图片印章 ----
    AnnotSpec imageStamp;
    imageStamp.kind = AnnotKind::Stamp;
    imageStamp.page = 0;
    imageStamp.rect = rectOf(300, 650, 420, 710);
    imageStamp.stampImage = png;
    imageStamp.stampName = "印章";
    const fs::path stampPdf = dir / "image-stamp.pdf";
    st = backend->annotate(blank, stampPdf, {imageStamp});
    check(st.ok(), "用图片做印章: " + st.toString());
    RasterImage stampRaster;
    check(renderPage(stampPdf, &stampRaster), "渲染图片印章");
    check(isReddish(pixelAt(stampRaster, 360, 680)), "印章图片中心是红的 " +
                                                          describe(pixelAt(stampRaster, 360, 680)));

    // 改大小后图片还在（复用已有外观图片）
    auto stampList = backend->listAnnotations(stampPdf);
    int stampId = 0;
    if (stampList.ok() && !stampList.value().empty()) stampId = stampList.value().front().id;
    AnnotEdit stampEdit;
    stampEdit.id = stampId;
    stampEdit.rectSet = true;
    stampEdit.rect = rectOf(320, 660, 400, 700);
    const fs::path stampResized = dir / "image-stamp-resized.pdf";
    st = backend->updateAnnotations(stampPdf, stampResized, {stampEdit});
    check(st.ok(), "调整图片印章大小: " + st.toString());
    RasterImage resizedRaster;
    check(renderPage(stampResized, &resizedRaster), "渲染调整后的印章");
    check(isReddish(pixelAt(resizedRaster, 360, 680)), "调整后图片还在 " +
                                                           describe(pixelAt(resizedRaster, 360, 680)));

    // ---- 7. 加密文档不给密码要报错 ----
    const fs::path enc = dir / "enc.pdf";
    check(backend->encrypt(blank, enc, "u", "o", 0).ok(), "生成加密文档");
    {
        auto bad = backend->listAnnotations(enc);
        check(!bad.ok(), "加密文档不给密码列举失败（而不是返回空表）");
    }

    std::cout << "\n" << (g_failures == 0 ? "全部通过" : "有失败项") << "：失败 " << g_failures
              << " 项\n";
    return g_failures == 0 ? 0 : 1;
}
