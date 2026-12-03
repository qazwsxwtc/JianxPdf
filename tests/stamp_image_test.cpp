// 手写签名（图片盖章）的端到端测试：
//   造一张空白 A4 → 用后端把一张红色小图贴到指定选区 → 渲染回来逐像素检查。
// 覆盖最容易出错的路：等比落位、拉伸铺满、旋转 90°、半透明、/Rotate 页面、
// 图片方向（四象限彩图贴上后不许上下/左右镜像——手写签名“倒过来”就是这条翻的）。
// 只在启用 MuPDF 的构建里编（见 tests/CMakeLists.txt）。

#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>

#include <mupdf/fitz.h>

#include "jianxpdf/config.hpp"
#include "jianxpdf/pdf_backend.hpp"

namespace fs = std::filesystem;
using namespace pw;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& what) {
    std::cout << (cond ? "  [ok]   " : "  [FAIL] ") << what << "\n";
    if (!cond) ++g_failures;
}

// 现场写一张纯红 PNG（40×20），不依赖任何图片素材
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
            if (n > 3) samples[i * n + 3] = 255;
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

// 现场写一张四象限彩色 PNG（左上红、右上绿、左下蓝、右下黄）。
// 纯色图看不出方向，这张图用来抓“签名上下/左右镜像”这类错误。
bool makeQuadPng(fz_context* ctx, const fs::path& path, int size) {
    fz_pixmap* pix = nullptr;
    bool ok = true;
    fz_try(ctx) {
        pix = fz_new_pixmap(ctx, fz_device_rgb(ctx), size, size, nullptr, 0);
        unsigned char* samples = fz_pixmap_samples(ctx, pix);
        const int n = fz_pixmap_components(ctx, pix);
        const int stride = fz_pixmap_stride(ctx, pix);
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const bool left = x < size / 2;
                const bool top = y < size / 2;
                int rgb[3] = {220, 20, 20};           // 左上：红
                if (!left && top) rgb[0] = 20, rgb[1] = 180, rgb[2] = 20;      // 右上：绿
                if (left && !top) rgb[0] = 20, rgb[1] = 20, rgb[2] = 220;      // 左下：蓝
                if (!left && !top) rgb[0] = 230, rgb[1] = 200, rgb[2] = 20;    // 右下：黄
                unsigned char* px = samples + static_cast<std::size_t>(y) * stride + x * n;
                px[0] = static_cast<unsigned char>(rgb[0]);
                px[1] = static_cast<unsigned char>(rgb[1]);
                px[2] = static_cast<unsigned char>(rgb[2]);
                if (n > 3) px[3] = 255;
            }
        }
        fz_save_pixmap_as_png(ctx, pix, path.string().c_str());
    }
    fz_catch(ctx) {
        std::cout << "  生成四象限 PNG 失败: " << fz_caught_message(ctx) << "\n";
        ok = false;
    }
    if (pix != nullptr) fz_drop_pixmap(ctx, pix);
    return ok;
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

bool isReddish(const Rgb& c) { return c.r > 160 && c.g < 110 && c.b < 110; }
bool isGreenish(const Rgb& c) { return c.g > 140 && c.r < 110 && c.b < 110; }
bool isBluish(const Rgb& c) { return c.b > 160 && c.r < 110 && c.g < 110; }
bool isYellowish(const Rgb& c) { return c.r > 170 && c.g > 140 && c.b < 110; }
bool isWhitish(const Rgb& c) { return c.r > 235 && c.g > 235 && c.b > 235; }

std::string describe(const Rgb& c) {
    return "rgb(" + std::to_string(c.r) + "," + std::to_string(c.g) + "," + std::to_string(c.b) + ")";
}

}  // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / "jianxpdf_stamp_test";
    std::error_code ec;
    fs::create_directories(dir, ec);

    const fs::path blank = dir / "blank.pdf";
    const fs::path png = dir / "sign.png";

    fz_context* mctx = fz_new_context(nullptr, nullptr, FZ_STORE_UNLIMITED);
    check(mctx != nullptr, "创建 MuPDF 上下文");
    if (mctx == nullptr) return 1;
    check(makeRedPng(mctx, png, 40, 20), "写出 40×20 红色签名图");
    fz_drop_context(mctx);

    Config config;
    auto backend = makePdfBackend(config);
    check(backend != nullptr && backend->available(), "PDF 后端可用");

    // 空白 A4 作为底稿
    std::vector<PageRef> pages(1);
    Status st = backend->assemble(pages, blank);
    check(st.ok(), "生成空白 A4: " + st.toString());

    auto renderPage = [&](const fs::path& pdf, RasterImage* out) -> bool {
        auto doc = backend->open(pdf);
        if (!doc.ok()) {
            std::cout << "  打开失败: " << doc.status().toString() << "\n";
            return false;
        }
        return doc.value()->renderPage(0, 1.0f, out).ok();
    };

    // ---- 1. 等比落位：画像等比装进 100×50 的框并居中 ----
    {
        const fs::path out = dir / "contain.pdf";
        ImageStampSpec spec;
        spec.page = 0;
        spec.rect = RectD{100, 100, 200, 150};
        spec.imagePath = png;
        Status stampSt = backend->stampImage(blank, out, spec);
        check(stampSt.ok(), "等比插入: " + stampSt.toString());

        RasterImage raster;
        check(renderPage(out, &raster), "渲染结果页");
        const Rgb center = pixelAt(raster, 150, 125);
        const Rgb outside = pixelAt(raster, 40, 40);
        check(isReddish(center), "框中心是签名颜色 " + describe(center));
        check(isWhitish(outside), "框外保持白纸 " + describe(outside));
    }

    // ---- 2. 拉伸铺满：框 120×40，图 2:1 → 拉伸后右下角也是红的 ----
    {
        const fs::path out = dir / "stretch.pdf";
        ImageStampSpec spec;
        spec.page = 0;
        spec.rect = RectD{100, 300, 220, 340};
        spec.imagePath = png;
        spec.keepAspect = false;
        Status stampSt = backend->stampImage(blank, out, spec);
        check(stampSt.ok(), "拉伸插入: " + stampSt.toString());

        RasterImage raster;
        check(renderPage(out, &raster), "渲染结果页");
        const Rgb corner = pixelAt(raster, 215, 335);
        check(isReddish(corner), "拉伸后右下角仍是签名色（证明铺满而非居中） " + describe(corner));
    }

    // ---- 3. 旋转 90°：80×40 的横图在 80×80 框里转成竖的 ----
    {
        const fs::path out = dir / "rotate.pdf";
        ImageStampSpec spec;
        spec.page = 0;
        spec.rect = RectD{300, 500, 380, 580};
        spec.imagePath = png;
        spec.rotateDeg = 90.0;
        Status stampSt = backend->stampImage(blank, out, spec);
        check(stampSt.ok(), "旋转插入: " + stampSt.toString());

        RasterImage raster;
        check(renderPage(out, &raster), "渲染结果页");
        const Rgb rotatedInside = pixelAt(raster, 340, 505);   // 旋转后才落在笔迹里
        const Rgb unrotatedInside = pixelAt(raster, 305, 540); // 不转才会红，转了应该是白的
        check(isReddish(rotatedInside), "旋转后上方出现笔迹 " + describe(rotatedInside));
        check(isWhitish(unrotatedInside), "旋转后左侧空出来 " + describe(unrotatedInside));
    }

    // ---- 4. 半透明：50% 不透明度叠在白纸上，红被冲淡但明显不是白 ----
    {
        const fs::path out = dir / "opacity.pdf";
        ImageStampSpec spec;
        spec.page = 0;
        spec.rect = RectD{100, 600, 200, 650};
        spec.imagePath = png;
        spec.opacity = 0.5;
        Status stampSt = backend->stampImage(blank, out, spec);
        check(stampSt.ok(), "半透明插入: " + stampSt.toString());

        RasterImage raster;
        check(renderPage(out, &raster), "渲染结果页");
        const Rgb blended = pixelAt(raster, 150, 625);
        check(blended.g > 80 && blended.g < 200 && blended.r > 200,
              "半透明后是红白混合色 " + describe(blended));
    }

    // ---- 5. 页面 /Rotate 90：签名仍要落在"显示空间"里框的位置 ----
    {
        const fs::path rotatedBlank = dir / "blank-rotated.pdf";
        std::vector<PageRef> rotatedPages(1);
        rotatedPages[0].rotateDelta = 90;
        check(backend->assemble(rotatedPages, rotatedBlank).ok(), "生成 /Rotate 90 的空白页");

        const fs::path out = dir / "rotated-page.pdf";
        ImageStampSpec spec;
        spec.page = 0;
        spec.rect = RectD{100, 100, 200, 150};
        spec.imagePath = png;
        Status stampSt = backend->stampImage(rotatedBlank, out, spec);
        check(stampSt.ok(), "旋转页面插入: " + stampSt.toString());

        auto doc = backend->open(out);
        RasterImage raster;
        check(doc.ok() && doc.value()->renderPage(0, 1.0f, &raster).ok(), "渲染旋转结果页");
        const Rgb center = pixelAt(raster, 150, 125);
        const Rgb elsewhere = pixelAt(raster, 500, 400);
        check(isReddish(center), "旋转页面上仍落在框中心 " + describe(center));
        check(isWhitish(elsewhere), "旋转页面其它位置保持白纸 " + describe(elsewhere));
    }

    // ---- 6. 方向：四象限图贴上去不能上下/左右镜像（手写签名"倒过来"就是这里翻的） ----
    {
        const fs::path quad = dir / "quad.png";
        fz_context* qctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
        check(qctx != nullptr && makeQuadPng(qctx, quad, 100), "写出 100×100 四象限图");
        if (qctx != nullptr) fz_drop_context(qctx);

        const fs::path out = dir / "quad-stamp.pdf";
        ImageStampSpec spec;
        spec.page = 0;
        spec.rect = RectD{100, 700, 200, 800};
        spec.imagePath = quad;
        Status stampSt = backend->stampImage(blank, out, spec);
        check(stampSt.ok(), "四象限图插入: " + stampSt.toString());

        RasterImage raster;
        check(renderPage(out, &raster), "渲染四象限结果页");
        const Rgb tl = pixelAt(raster, 125, 725);
        const Rgb tr = pixelAt(raster, 175, 725);
        const Rgb bl = pixelAt(raster, 125, 775);
        const Rgb br = pixelAt(raster, 175, 775);
        check(isReddish(tl), "左上角仍是红色（没被上下/左右翻） " + describe(tl));
        check(isGreenish(tr), "右上角仍是绿色 " + describe(tr));
        check(isBluish(bl), "左下角仍是蓝色 " + describe(bl));
        check(isYellowish(br), "右下角仍是黄色 " + describe(br));
    }

    // ---- 7. 参数校验 ----
    {
        ImageStampSpec spec;
        spec.page = 0;
        spec.rect = RectD{0, 0, 10, 10};
        spec.imagePath = png;
        const fs::path out = dir / "empty.pdf";
        ImageStampSpec emptyRect = spec;
        emptyRect.rect = RectD{0, 0, 0, 0};
        check(!backend->stampImage(blank, out, emptyRect).ok(), "空选区被拒绝");

        ImageStampSpec badPage = spec;
        badPage.page = 9;
        check(!backend->stampImage(blank, out, badPage).ok(), "越界页码被拒绝");
    }

    if (g_failures == 0) {
        fs::remove_all(dir, ec);
    } else {
        std::cout << "\n产物保留在: " << dir.string() << "\n";
    }
    std::cout << (g_failures == 0 ? "\n全部通过\n" : "\n有失败项\n");
    return g_failures == 0 ? 0 : 1;
}
