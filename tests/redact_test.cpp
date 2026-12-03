// 红敏脱敏的端到端冒烟：现场做一份含各类敏感信息的 PDF → 脱敏 → 重新抽文字，
// 验证命中文字确实从内容流里被删掉、普通文字保留、没命中时不生成文件。
// 只在启用 MuPDF 的构建里编（见 tests/CMakeLists.txt）。

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include "jianxpdf/config.hpp"
#include "jianxpdf/pdf_backend.hpp"
#include "jianxpdf/redact.hpp"

namespace fs = std::filesystem;
using namespace pw;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& what) {
    std::cout << (cond ? "  [ok]   " : "  [FAIL] ") << what << "\n";
    if (!cond) ++g_failures;
}

void drawLine(fz_context* ctx, fz_device* dev, fz_font* font, float y, const char* utf8) {
    fz_text* text = nullptr;
    fz_try(ctx) {
        text = fz_new_text(ctx);
        fz_matrix trm = fz_make_matrix(12.0f, 0.0f, 0.0f, -12.0f, 40.0f, y);
        fz_show_string(ctx, text, font, trm, utf8, 0, 0, FZ_BIDI_LTR, FZ_LANG_UNSET);
        const float black[3] = {0.0f, 0.0f, 0.0f};
        fz_fill_text(ctx, dev, text, fz_identity, fz_device_rgb(ctx), black, 1.0f,
                     fz_default_color_params);
    }
    fz_always(ctx) { fz_drop_text(ctx, text); }
    fz_catch(ctx) { fz_rethrow(ctx); }
}

// 生成一份测试 PDF；返回是否成功。只放 ASCII 样本，避免为了中文地址内嵌整份 CJK 字体。
bool makeSamplePdf(const fs::path& path, bool withSensitive) {
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_UNLIMITED);
    if (ctx == nullptr) return false;

    bool ok = true;
    fz_document_writer* writer = nullptr;
    fz_font* latin = nullptr;

    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        writer = fz_new_document_writer(ctx, path.string().c_str(), "pdf", nullptr);
        latin = fz_new_base14_font(ctx, "Helvetica");

        fz_device* dev = fz_begin_page(ctx, writer, fz_make_rect(0, 0, 595, 842));
        fz_try(ctx) {
            if (withSensitive) {
                drawLine(ctx, dev, latin, 60, "Tel: 13800138000");
                drawLine(ctx, dev, latin, 90, "Mail: alice@example.com");
                drawLine(ctx, dev, latin, 120, "Card: 4111 1111 1111 1111");
                drawLine(ctx, dev, latin, 150, "Passport: E12345678");
            }
            drawLine(ctx, dev, latin, 230, "Keep this ordinary line.");
        }
        fz_always(ctx) { fz_end_page(ctx, writer); }
        fz_catch(ctx) { fz_rethrow(ctx); }
    }
    fz_catch(ctx) {
        std::cout << "  生成测试 PDF 失败: " << fz_caught_message(ctx) << "\n";
        ok = false;
    }

    fz_try(ctx) { fz_close_document_writer(ctx, writer); }
    fz_catch(ctx) { ok = false; }
    if (latin != nullptr) fz_drop_font(ctx, latin);
    fz_drop_context(ctx);
    return ok;
}

std::string pageTextOf(const std::string& pdf) {
    Config config = loadConfig(fs::path("C:/fake/jianxpdf.exe"));
    auto backend = makePdfBackend(config);
    if (!backend) return std::string();
    auto opened = backend->open(pdf);
    if (!opened.ok()) return std::string();
    std::string text;
    if (!opened.value()->pageText(0, &text).ok()) return std::string();
    return text;
}

}  // namespace

int main(int argc, char** argv) {
    // 手动检查入口：jianxpdf_redact_test <某个真实 PDF>
    if (argc > 1) {
        Config cfg = loadConfig(fs::path("C:/fake/jianxpdf.exe"));
        auto realBackend = makePdfBackend(cfg);
        RedactOptions realOptions;
        realOptions.kinds = kRedactAllKinds;
        RedactReport realReport;
        const fs::path realOut = fs::temp_directory_path() / "jianxpdf_redact_manual.pdf";
        const Status realStatus =
            realBackend->redactSensitive(argv[1], realOut, realOptions, std::string(),
                                         &realReport);
        std::cout << realStatus.toString() << " total=" << realReport.total
                  << " pages=" << realReport.pages << " phone=" << realReport.phone
                  << " id=" << realReport.idCard << " bank=" << realReport.bankCard
                  << " passport=" << realReport.passport << " email=" << realReport.email
                  << " address=" << realReport.address << "\n";
        return realStatus.ok() ? 0 : 1;
    }

    const fs::path dir = fs::temp_directory_path() / "jianxpdf_redact_test";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path src = dir / "sample.pdf";
    const fs::path out = dir / "sample_redacted.pdf";
    const fs::path plain = dir / "plain.pdf";
    const fs::path plainOut = dir / "plain_redacted.pdf";
    fs::remove(out, ec);
    fs::remove(plainOut, ec);

    std::cout << "生成样本\n";
    const bool made = makeSamplePdf(src, true) && makeSamplePdf(plain, false);
    check(made, "样本 PDF 生成成功");
    if (!made) return 1;


    Config config = loadConfig(fs::path("C:/fake/jianxpdf.exe"));
    auto backend = makePdfBackend(config);
    check(backend != nullptr && backend->available(), "PDF 后端可用");

    std::cout << "六类全选脱敏\n";
    RedactOptions opt;
    opt.kinds = kRedactAllKinds;
    RedactReport report;
    const Status st = backend->redactSensitive(src, out, opt, std::string(), &report);
    check(st.ok(), "脱敏返回成功: " + st.toString());
    check(report.total >= 4, "命中至少 4 处（实得 " + std::to_string(report.total) + "）");
    check(report.phone == 1, "手机号 1 处（实得 " + std::to_string(report.phone) + "）");
    check(report.email == 1, "邮箱 1 处（实得 " + std::to_string(report.email) + "）");
    check(report.bankCard == 1, "银行卡 1 处（实得 " + std::to_string(report.bankCard) + "）");
    check(report.passport == 1, "护照号 1 处（实得 " + std::to_string(report.passport) + "）");
    check(report.idCard == 0, "普通数字不被当成身份证（实得 " +
                                  std::to_string(report.idCard) + "）");
    check(fs::exists(out), "输出文件已生成");

    const std::string after = pageTextOf(out.string());
    check(!after.empty(), "能重新抽出脱敏后的文字");
    check(after.find("13800138000") == std::string::npos, "手机号已从内容流删除");
    check(after.find("alice@example.com") == std::string::npos, "邮箱已从内容流删除");
    check(after.find("4111") == std::string::npos, "银行卡号已从内容流删除");
    check(after.find("E12345678") == std::string::npos, "护照号已从内容流删除");
    check(after.find("Keep this ordinary line") != std::string::npos, "普通文字保留");

    std::cout << "未命中时不生成文件\n";
    RedactReport plainReport;
    const Status plainSt =
        backend->redactSensitive(plain, plainOut, opt, std::string(), &plainReport);
    check(plainSt.ok(), "无命中返回成功");
    check(plainReport.total == 0, "无命中计数为 0");
    check(!fs::exists(plainOut), "无命中不生成输出文件");

    std::cout << (g_failures == 0 ? "\n全部通过\n" : "\n有失败项\n");
    return g_failures == 0 ? 0 : 1;
}


