// MuPDF 后端。
// 仅在 CMake 里 JIANXPDF_WITH_MUPDF=ON 且找到 SDK 时参与编译。
//
// 说明：MuPDF 的 C API 在不同发行版之间偶有签名调整（尤其 fz_show_string / 文档写入器），
// 这里用的是 1.23+ / 1.24+ 常见签名；如果你手上的 SDK 版本不同，编译器会直接指出位置，
// 按提示改参数即可，接口层（IPdfBackend）不用动。

#include "jianxpdf/pdf_backend.hpp"
#include "jianxpdf/i18n.hpp"
#include "jianxpdf/signature.hpp"

#if defined(JIANXPDF_HAVE_MUPDF)

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#if defined(JIANXPDF_HAVE_OPENSSL)
// 只用到 crypto（读 .pfx、生成 PKCS#7、校验摘要），不碰 TLS，所以不需要 libssl。
#include <openssl/bio.h>
#include <openssl/cms.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pkcs12.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "jianxpdf/ocr.hpp"
#include "jianxpdf/path_util.hpp"
#include "redact_detect.hpp"

namespace pw {
namespace {

constexpr float kMaxRenderPixels = 16384.0f * 16384.0f;

// ---------------------------------------------------------------------------
// 路径桥接：中文文件名的读写
// MuPDF 的窄路径接口内部是 fopen，按系统 ANSI 代码页解释文件名。中文系统上
// UTF-8 的字节恰好能当 GBK 用，一旦换到英文系统，含中文的文件名就全打不开，
// 表现是「文件明明在桌面，却报文件不存在」。这里统一绕开窄路径：
//   打开 → fz_open_file_w（宽字符）
//   保存 → _wfopen + fz_new_output_with_file_ptr + pdf_write_document
//   读图 → fz_open_file_w + fz_read_all + fz_new_image_from_buffer
// ---------------------------------------------------------------------------

static pdf_document* openPdfDocU8(fz_context* ctx, const fs::path& p) {
#ifdef _WIN32
    fz_stream* stm = fz_open_file_w(ctx, fsPathLong(p).wstring().c_str());
    pdf_document* doc = nullptr;
    fz_var(doc);
    fz_try(ctx) { doc = pdf_open_document_with_stream(ctx, stm); }
    fz_always(ctx) { fz_drop_stream(ctx, stm); }
    fz_catch(ctx) { fz_rethrow(ctx); }
    return doc;
#else
    return pdf_open_document(ctx, fsUtf8(p).c_str());
#endif
}

// 加密文档的就地认证：password 为空报“需要密码”，密码不对报“密码错误”。
// 用 pdf 层的 needs/authenticate，fz 层的 needs_password 认证成功后仍可能为真，不能拿来判断。
// 返回 false 时 why 里是可直接展示的原因，调用方按自己的 failed/msg 风格处理。
static bool authenticatePdf(fz_context* ctx, pdf_document* doc, const std::string& password,
                            std::string* why) {
    if (pdf_needs_password(ctx, doc) == 0) return true;
    if (password.empty()) {
        *why = pw::i18n::t("文档已加密，需要密码");
        return false;
    }
    if (pdf_authenticate_password(ctx, doc, password.c_str()) != 0) return true;
    *why = pw::i18n::t("文档已加密，密码错误");
    return false;
}

static fz_document* openAnyDocU8(fz_context* ctx, const fs::path& p) {
#ifdef _WIN32
    fz_stream* stm = fz_open_file_w(ctx, fsPathLong(p).wstring().c_str());
    fz_document* doc = nullptr;
    fz_var(doc);
    fz_try(ctx) { doc = fz_open_document_with_stream(ctx, "application/pdf", stm); }
    fz_always(ctx) { fz_drop_stream(ctx, stm); }
    fz_catch(ctx) { fz_rethrow(ctx); }
    return doc;
#else
    return fz_open_document(ctx, fsUtf8(p).c_str());
#endif
}

static void savePdfDocU8(fz_context* ctx, pdf_document* doc, const fs::path& p,
                         const pdf_write_options* opts, const wchar_t* mode = L"wb") {
#ifdef _WIN32
    FILE* f = ::_wfopen(fsPathLong(p).wstring().c_str(), mode);
    if (f == nullptr) {
        // MuPDF 的错误缓冲只有两百来字节，整条超长路径塞进去会被截断、失去诊断价值，
        // 所以只报「文件名片段的字符数 + 尾部一段」，并点出两个真实原因：
        // 单段名超过 255 字符、或目录不存在/被占用。
        // 字符数按 UTF-16 计（Windows 的 255 上限就是按 UTF-16 码元算的；Emoji 占两个，
        // 正好也是最容易顶爆长度的字符）；截尾也按宽字符切，避免把一个多字节字符切成半截。
        const std::wstring leafW = p.filename().wstring();
        const std::size_t n = leafW.size();
        std::size_t start = n > 24 ? n - 24 : 0;
        if (start > 0 && start < n && leafW[start] >= 0xDC00 && leafW[start] <= 0xDFFF) --start;
        const std::wstring tailW = start > 0 ? L"…" + leafW.substr(start) : leafW;
        fz_throw(ctx, FZ_ERROR_ARGUMENT,
                 pw::i18n::t("cannot write file（无法写文件，名称 %d 字符，超过 255 或路径非法）: %s"),
                 static_cast<int>(n), wideToUtf8(tailW).c_str());
    }
    fz_output* out = nullptr;
    fz_var(out);
    fz_try(ctx) {
        out = fz_new_output_with_file_ptr(ctx, f);
        pdf_write_document(ctx, doc, out, opts);
    }
    fz_always(ctx) {
        // MuPDF 要求先 close（把缓冲区刷进 FILE*），再 drop；否则会打
        // "warning: dropping unclosed output"，且末尾数据可能没落盘。
        if (out != nullptr) fz_close_output(ctx, out);
        fz_drop_output(ctx, out);
    }
    fz_catch(ctx) { fz_rethrow(ctx); }
#else
    pdf_save_document(ctx, doc, fsUtf8(p).c_str(), opts);
#endif
}

static fz_image* loadImageU8(fz_context* ctx, const fs::path& p) {
#ifdef _WIN32
    fz_stream* stm = fz_open_file_w(ctx, fsPathLong(p).wstring().c_str());
    fz_buffer* buf = nullptr;
    fz_image* img = nullptr;
    fz_var(buf);
    fz_var(img);
    fz_try(ctx) {
        buf = fz_read_all(ctx, stm, 0);
        img = fz_new_image_from_buffer(ctx, buf);
    }
    fz_always(ctx) {
        fz_drop_buffer(ctx, buf);
        fz_drop_stream(ctx, stm);
    }
    fz_catch(ctx) { fz_rethrow(ctx); }
    return img;
#else
    return fz_new_image_from_file(ctx, fsUtf8(p).c_str());
#endif
}

// MuPDF 的 stext 给的是 Unicode 码位（fz_stext_char::c），必须按 UTF-8 编码输出，
// 否则中文/日文/韩文会被压成一个 '?'。core 对外统一用 UTF-8。
void appendUtf8(std::string* out, int cp) {
    if (out == nullptr || cp < 0 || cp > 0x10FFFF) return;
    if (cp < 0x80) {
        out->push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

class MuPdfDocument : public IPdfDocument {
public:
    MuPdfDocument(fz_context* ctx, fz_document* doc, int maxSide) : ctx_(ctx), doc_(doc), maxSide_(maxSide) {}

    ~MuPdfDocument() override {
        if (doc_ != nullptr) fz_drop_document(ctx_, doc_);
        if (ctx_ != nullptr) fz_drop_context(ctx_);
    }

    const DocumentInfo& info() const override { return info_; }

    // 由 backend 在 open 完成后填充（页数等信息只有 backend 侧知道）
    void setInfo(const DocumentInfo& info) {
        info_ = info;
    }

    Status pageInfo(int pageIndex, PageInfo* out) const override {
        if (out == nullptr) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("out 为空"));
        char msg[512] = {0};
        bool failed = false;
        fz_page* page = nullptr;
        fz_rect bounds = fz_empty_rect;
        fz_try(ctx_) {
            page = fz_load_page(ctx_, doc_, pageIndex);
            bounds = fz_bound_page(ctx_, page);
        }
        fz_catch(ctx_) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx_));
            failed = true;
        }
        if (page != nullptr) fz_drop_page(ctx_, page);
        if (failed) return Status::error(ErrorCode::IoError, msg);
        if (fz_is_empty_rect(bounds)) return Status::error(ErrorCode::IoError, pw::i18n::t("页面尺寸为空"));

        out->index = pageIndex;
        out->widthPt = bounds.x1 - bounds.x0;
        out->heightPt = bounds.y1 - bounds.y0;
        out->rotationDeg = 0.0;  // fz_bound_page 已包含 /Rotate 效果
        return Status::success();
    }

    Status pageText(int pageIndex, std::string* out) const override {
        if (out == nullptr) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("out 为空"));
        out->clear();
        char msg[512] = {0};
        bool failed = false;

        fz_page* page = nullptr;
        fz_stext_page* stext = nullptr;
        fz_try(ctx_) {
            page = fz_load_page(ctx_, doc_, pageIndex);
            fz_stext_options opts{};
            opts.flags = FZ_STEXT_PRESERVE_LIGATURES | FZ_STEXT_PRESERVE_WHITESPACE;
            stext = fz_new_stext_page_from_page(ctx_, page, &opts);
        }
        fz_catch(ctx_) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx_));
            failed = true;
        }
        if (failed) {
            if (page != nullptr) fz_drop_page(ctx_, page);
            return Status::error(ErrorCode::IoError, msg);
        }

        std::string text;
        for (fz_stext_block* block = stext->first_block; block != nullptr; block = block->next) {
            if (block->type != FZ_STEXT_BLOCK_TEXT) continue;
            for (fz_stext_line* line = block->u.t.first_line; line != nullptr; line = line->next) {
                for (fz_stext_char* ch = line->first_char; ch != nullptr; ch = ch->next) {
                    if (ch->c >= 32) {
                        appendUtf8(&text, ch->c);
                    }
                }
                text.push_back('\n');
            }
            text.push_back('\n');
        }

        fz_drop_stext_page(ctx_, stext);
        fz_drop_page(ctx_, page);
        *out = std::move(text);
        return Status::success();
    }

    // 逐字版面：预览选字用。和 pageText 同一个 stext，只是把每个字的 quad 也带出去。
    // 空格的保留靠 FZ_STEXT_PRESERVE_WHITESPACE（正文里真有空格才给），
    // 靠定位排版、压根没写空格字形的 PDF，前端会按字间距自己补空格。
    Status pageTextLayout(int pageIndex, std::vector<TextChar>* out) const override {
        if (out == nullptr) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("out 为空"));
        out->clear();
        char msg[512] = {0};
        bool failed = false;

        fz_page* page = nullptr;
        fz_stext_page* stext = nullptr;
        fz_try(ctx_) {
            page = fz_load_page(ctx_, doc_, pageIndex);
            fz_stext_options opts{};
            opts.flags = FZ_STEXT_PRESERVE_LIGATURES | FZ_STEXT_PRESERVE_WHITESPACE;
            stext = fz_new_stext_page_from_page(ctx_, page, &opts);
        }
        fz_catch(ctx_) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx_));
            failed = true;
        }
        if (failed) {
            if (page != nullptr) fz_drop_page(ctx_, page);
            return Status::error(ErrorCode::IoError, msg);
        }

        int lineNo = 0;
        for (fz_stext_block* block = stext->first_block; block != nullptr; block = block->next) {
            if (block->type != FZ_STEXT_BLOCK_TEXT) continue;
            for (fz_stext_line* line = block->u.t.first_line; line != nullptr; line = line->next) {
                for (fz_stext_char* ch = line->first_char; ch != nullptr; ch = ch->next) {
                    // 控制字符（换行、制表）不进版面：换行由 line 号表达，制表没有意义
                    if (ch->c < 32) continue;
                    // quad 已经是显示空间（与 textInRect / searchTextInDoc 一致，不能再乘 ctm）
                    const fz_rect r = fz_rect_from_quad(ch->quad);
                    TextChar tc;
                    appendUtf8(&tc.text, ch->c);
                    tc.rect.x0 = static_cast<double>(r.x0);
                    tc.rect.y0 = static_cast<double>(r.y0);
                    tc.rect.x1 = static_cast<double>(r.x1);
                    tc.rect.y1 = static_cast<double>(r.y1);
                    tc.line = lineNo;
                    tc.size = static_cast<double>(ch->size);
                    out->push_back(std::move(tc));
                }
                ++lineNo;  // 空行也要占一个行号，换行判断才不会把上下两行并成一行
            }
        }

        fz_drop_stext_page(ctx_, stext);
        fz_drop_page(ctx_, page);
        return Status::success();
    }

    Status renderPage(int pageIndex, float zoom, RasterImage* out) const override {
        if (out == nullptr) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("out 为空"));
        if (zoom <= 0.0f) zoom = 1.0f;

        float z = zoom;
        // 先按当前 zoom 估算像素尺寸，超限则整体降采样，避免 4K 屏 + 超大页面把内存打爆
        {
            PageInfo pi;
            if (pageInfo(pageIndex, &pi).ok()) {
                float w = static_cast<float>(pi.widthPt) * z;
                float h = static_cast<float>(pi.heightPt) * z;
                float longSide = std::max(w, h);
                if (longSide > static_cast<float>(maxSide_)) z *= static_cast<float>(maxSide_) / longSide;
                if (w * h > kMaxRenderPixels) {
                    float scale = std::sqrt(kMaxRenderPixels / (w * h));
                    z *= scale;
                }
            }
        }

        char msg[512] = {0};
        bool failed = false;
        fz_pixmap* pix = nullptr;
        fz_page* page = nullptr;
        fz_var(pix);
        fz_var(page);
        fz_try(ctx_) {
            page = fz_load_page(ctx_, doc_, pageIndex);
            // 别的软件写出来的批注未必带 /AP 外观流（常见于只写 /QuadPoints、/C 的生成器）。
            // pdf_process_annot 碰到没有 /AP 的批注直接 return，页面上会一条都看不到。
            // pdf_update_page 会给这类批注合成一份临时外观（local xref，不写回文件），
            // 这样“读到的批注”和“看到的批注”才对得上。合成失败不影响页面本身渲染。
            fz_try(ctx_) {
                pdf_update_page(ctx_, pdf_page_from_fz_page(ctx_, page));
            }
            fz_catch(ctx_) { fz_report_error(ctx_); }
            fz_matrix ctm = fz_scale(z, z);
            pix = fz_new_pixmap_from_page(ctx_, page, ctm, fz_device_rgb(ctx_), 0);
        }
        fz_catch(ctx_) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx_));
            failed = true;
        }
        if (page != nullptr) fz_drop_page(ctx_, page);
        if (failed || pix == nullptr) {
            if (pix != nullptr) fz_drop_pixmap(ctx_, pix);
            return Status::error(ErrorCode::IoError, failed ? msg : pw::i18n::t("渲染失败"));
        }

        int w = pix->w;
        int h = pix->h;
        int n = pix->n;
        int stride = pix->stride;
        out->reset(w, h);

        for (int y = 0; y < h; ++y) {
            const unsigned char* src = pix->samples + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride);
            unsigned char* dst = out->rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u;
            for (int x = 0; x < w; ++x) {
                if (n >= 4) {
                    // RGB + alpha：合成到白底，UI 不必再处理透明
                    int a = src[3];
                    dst[0] = static_cast<unsigned char>((src[0] * a + 255 * (255 - a)) / 255);
                    dst[1] = static_cast<unsigned char>((src[1] * a + 255 * (255 - a)) / 255);
                    dst[2] = static_cast<unsigned char>((src[2] * a + 255 * (255 - a)) / 255);
                } else if (n == 3) {
                    dst[0] = src[0];
                    dst[1] = src[1];
                    dst[2] = src[2];
                } else {
                    dst[0] = dst[1] = dst[2] = src[0];
                }
                dst[3] = 255;
                src += n;
                dst += 4;
            }
        }

        fz_drop_pixmap(ctx_, pix);
        return Status::success();
    }

private:
    fz_context* ctx_ = nullptr;
    fz_document* doc_ = nullptr;
    int maxSide_ = 4096;
    DocumentInfo info_;
};

// 统一的写出参数：默认 options 全是 0（相当于不压缩），graft 之后体积会膨胀数倍，
// 所以这里打开 Flate 压缩。
pdf_write_options writeOptions() {
    pdf_write_options opts = pdf_default_write_options;
    opts.do_compress = 1;
    return opts;
}

// 把一段操作符文本变成内容流对象（流字典用 nullptr，仅带 /Length）
pdf_obj* addOpsStream(fz_context* ctx, pdf_document* doc, const std::string& ops) {
    fz_buffer* b = fz_new_buffer_from_copied_data(
        ctx, reinterpret_cast<const unsigned char*>(ops.data()), ops.size());
    pdf_obj* stream = nullptr;
    fz_try(ctx) { stream = pdf_add_stream(ctx, doc, b, nullptr, 1); }
    fz_always(ctx) { fz_drop_buffer(ctx, b); }
    fz_catch(ctx) { fz_rethrow(ctx); }
    return stream;
}

// 用 pdf_graft 直接搬运页面对象：保留矢量内容、透明蒙版和原始资源引用。
// 走 fz_document_writer("pdf") 的“重绘 + 蒸馏”路径会丢 image mask（透明通道），
// 而且慢得多——这是 MuPDF 自身 pdf 设备的限制，graft 绕开了它。
Status writeGraftedRange(fz_context* ctx, const std::vector<fs::path>& inputs, const fs::path& output,
                         int firstPageGlobal, int pageCount,
                         const std::string& password = std::string()) {
    char msg[512] = {0};
    bool failed = false;
    int skipped = firstPageGlobal;

    pdf_document* dst = nullptr;
    fz_try(ctx) { dst = pdf_create_document(ctx); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed || dst == nullptr) {
        if (dst != nullptr) pdf_drop_document(ctx, dst);
        return Status::error(ErrorCode::IoError, failed ? msg : pw::i18n::t("无法创建输出 PDF"));
    }

    for (const auto& in : inputs) {
        if (failed || pageCount <= 0) break;

        pdf_document* src = nullptr;
        fz_try(ctx) { src = openPdfDocU8(ctx, in); }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (failed || src == nullptr) {
            if (src != nullptr) pdf_drop_document(ctx, src);
            break;
        }

        std::string why;
        if (!authenticatePdf(ctx, src, password, &why)) {
            std::snprintf(msg, sizeof(msg), "%s", why.c_str());
            pdf_drop_document(ctx, src);
            failed = true;
            break;
        }

        int total = 0;
        fz_try(ctx) { total = pdf_count_pages(ctx, src); }
        fz_catch(ctx) { failed = true; }

        // 同一个输入文件共用一个 graft map，避免每页重复拷字体/图片
        pdf_graft_map* graft_map = nullptr;
        if (!failed) {
            fz_try(ctx) { graft_map = pdf_new_graft_map(ctx, dst); }
            fz_catch(ctx) {
                std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
                failed = true;
            }
        }

        for (int i = 0; !failed && i < total && pageCount > 0; ++i) {
            if (skipped > 0) { --skipped; continue; }
            fz_try(ctx) { pdf_graft_mapped_page(ctx, graft_map, -1, src, i); }
            fz_catch(ctx) { failed = true; }
            if (!failed) --pageCount;
        }
        if (graft_map != nullptr) pdf_drop_graft_map(ctx, graft_map);
        pdf_drop_document(ctx, src);
    }

    if (!failed) {
        pdf_write_options opts = writeOptions();
        if (opts.do_garbage < 3) opts.do_garbage = 3;
        fz_try(ctx) { savePdfDocU8(ctx, dst, output, &opts); }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }
    pdf_drop_document(ctx, dst);

    if (failed) return Status::error(ErrorCode::IoError, msg);
    return Status::success();
}

// 抽取指定页：按传入顺序逐页 graft，所以支持重排（不只是升序截取）。
Status writeGraftedPages(fz_context* ctx, const fs::path& input, const fs::path& output,
                         const std::vector<int>& pages, const std::string& password) {
    char msg[512] = {0};
    bool failed = false;

    pdf_document* dst = nullptr;
    pdf_document* src = nullptr;
    pdf_graft_map* graft_map = nullptr;

    fz_try(ctx) { dst = pdf_create_document(ctx); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed || dst == nullptr) {
        if (dst != nullptr) pdf_drop_document(ctx, dst);
        return Status::error(ErrorCode::IoError, failed ? msg : pw::i18n::t("无法创建输出 PDF"));
    }

    fz_try(ctx) { src = openPdfDocU8(ctx, input); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed || src == nullptr) {
        if (src != nullptr) pdf_drop_document(ctx, src);
        pdf_drop_document(ctx, dst);
        return Status::error(ErrorCode::IoError, failed ? msg : pw::i18n::t("无法打开源 PDF"));
    }

    int total = 0;
    fz_try(ctx) {
        if (pdf_needs_password(ctx, src) != 0) {
            if (!pdf_authenticate_password(ctx, src, password.c_str())) {
                std::snprintf(msg, sizeof(msg), "%s",
                              password.empty() ? pw::i18n::t("文档已加密，需要密码") : pw::i18n::t("文档已加密，密码错误"));
                failed = true;
            }
        }
        if (!failed) total = pdf_count_pages(ctx, src);
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }

    if (!failed) {
        for (int p : pages) {
            if (p < 0 || p >= total) {
                std::snprintf(msg, sizeof(msg), pw::i18n::t("页码 %d 超出范围（共 %d 页）"), p + 1, total);
                failed = true;
                break;
            }
        }
    }

    if (!failed) {
        fz_try(ctx) { graft_map = pdf_new_graft_map(ctx, dst); }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    for (int p : pages) {
        if (failed) break;
        fz_try(ctx) {
            // 同一个源文件共用一个 graft map：字体/图片只拷一次，页间复用
            pdf_graft_mapped_page(ctx, graft_map, -1, src, p);
        }
        fz_catch(ctx) { failed = true; }
    }

    if (!failed) {
        pdf_write_options opts = writeOptions();
        if (opts.do_garbage < 3) opts.do_garbage = 3;
        fz_try(ctx) { savePdfDocU8(ctx, dst, output, &opts); }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    if (graft_map != nullptr) pdf_drop_graft_map(ctx, graft_map);
    pdf_drop_document(ctx, src);
    pdf_drop_document(ctx, dst);

    if (failed) return Status::error(ErrorCode::IoError, msg);
    return Status::success();
}

// ---------------------------------------------------------------------------
// 页面装配引擎：删除 / 重排 / 旋转 / 裁剪 / 插入空白页 / 插入其他 PDF 页
// 都只是"输出页从哪来"这张表的不同填法，所以只在 graft 之上加一层。
// ---------------------------------------------------------------------------

int normalizeRotate(int deg) {
    int r = deg % 360;
    if (r < 0) r += 360;
    return r;
}

// 打开源文档并按需解密；失败时返回 nullptr 并给出可读原因
pdf_document* openSourceDocument(fz_context* ctx, const fs::path& path, const std::string& password,
                                 std::string* errMsg) {
    pdf_document* doc = nullptr;
    std::string err;
    bool failed = false;

    fz_try(ctx) { doc = openPdfDocU8(ctx, path); }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
        failed = true;
    }
    if (failed || doc == nullptr) {
        if (doc != nullptr) pdf_drop_document(ctx, doc);
        *errMsg = failed ? err : ("无法打开 " + fsUtf8(path.filename()));
        return nullptr;
    }

    bool needPassword = false;
    fz_try(ctx) { needPassword = pdf_needs_password(ctx, doc) != 0; }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
        failed = true;
    }
    if (!failed && needPassword) {
        bool authenticated = false;
        fz_try(ctx) { authenticated = pdf_authenticate_password(ctx, doc, password.c_str()) != 0; }
        fz_catch(ctx) {
            err = fz_caught_message(ctx);
            failed = true;
        }
        if (!failed && !authenticated) {
            *errMsg = password.empty() ? "文档已加密，需要密码" : "文档已加密，密码错误";
            pdf_drop_document(ctx, doc);
            return nullptr;
        }
    }
    if (failed) {
        *errMsg = err;
        pdf_drop_document(ctx, doc);
        return nullptr;
    }
    return doc;
}

// 在 graft 过来的页上叠加旋转 / 裁剪
void applyPageEdits(fz_context* ctx, pdf_document* doc, pdf_obj* pageobj, const PageRef& ref) {
    if (pageobj == nullptr) return;

    const int delta = normalizeRotate(ref.rotateDelta);
    if (delta != 0) {
        int base = 0;
        fz_try(ctx) { base = pdf_dict_get_inheritable_int(ctx, pageobj, PDF_NAME(Rotate)); }
        fz_catch(ctx) { base = 0; }
        pdf_dict_put_int(ctx, pageobj, PDF_NAME(Rotate), normalizeRotate(base + delta));
    }

    if (ref.hasCrop) {
        fz_rect media = fz_make_rect(0, 0, 595, 842);
        fz_try(ctx) { media = pdf_dict_get_inheritable_rect(ctx, pageobj, PDF_NAME(MediaBox)); }
        fz_catch(ctx) {}

        double x0 = media.x0 + ref.cropLeft;
        double y0 = media.y0 + ref.cropBottom;
        double x1 = media.x1 - ref.cropRight;
        double y1 = media.y1 - ref.cropTop;
        // 裁到负尺寸会直接生成坏页，退回不裁
        if (x1 - x0 < 1.0) { x0 = media.x0; x1 = media.x1; }
        if (y1 - y0 < 1.0) { y0 = media.y0; y1 = media.y1; }

        pdf_obj* arr = pdf_new_array(ctx, doc, 4);
        fz_try(ctx) {
            pdf_array_push_real(ctx, arr, x0);
            pdf_array_push_real(ctx, arr, y0);
            pdf_array_push_real(ctx, arr, x1);
            pdf_array_push_real(ctx, arr, y1);
            pdf_dict_put(ctx, pageobj, PDF_NAME(CropBox), arr);
        }
        fz_always(ctx) { pdf_drop_obj(ctx, arr); }
        fz_catch(ctx) { fz_rethrow(ctx); }
    }
}

Status writeAssembled(fz_context* ctx, const std::vector<PageRef>& pages, const fs::path& output,
                      const std::string& password) {
    std::string err;
    pdf_document* dst = nullptr;
    fz_try(ctx) { dst = pdf_create_document(ctx); }
    fz_catch(ctx) { return Status::error(ErrorCode::IoError, fz_caught_message(ctx)); }
    if (dst == nullptr) return Status::error(ErrorCode::IoError, pw::i18n::t("无法创建输出 PDF"));

    bool failed = false;
    // 同一个源文件只打开一次；它同时对应一个 graft map，保证对象只拷一次
    struct SrcEntry {
        std::string key;
        pdf_document* doc = nullptr;
        pdf_graft_map* map = nullptr;
    };
    std::vector<SrcEntry> srcCache;

    for (const PageRef& ref : pages) {
        if (failed) break;

        if (ref.source.empty()) {
            fz_buffer* contents = nullptr;
            pdf_obj* res = nullptr;
            pdf_obj* page = nullptr;
            fz_try(ctx) {
                res = pdf_new_dict(ctx, dst, 2);
                contents = fz_new_buffer(ctx, 8);
                page = pdf_add_page(ctx, dst,
                                    fz_make_rect(0, 0, ref.blankWidthPt, ref.blankHeightPt),
                                    normalizeRotate(ref.rotateDelta), res, contents);
                pdf_insert_page(ctx, dst, -1, page);
            }
            fz_always(ctx) {
                fz_drop_buffer(ctx, contents);
                pdf_drop_obj(ctx, res);
                pdf_drop_obj(ctx, page);
            }
            fz_catch(ctx) {
                err = fz_caught_message(ctx);
                failed = true;
            }
            continue;
        }

        pdf_document* src = nullptr;
        pdf_graft_map* map = nullptr;
        for (auto& item : srcCache) {
            if (item.key == fsUtf8(ref.source)) {
                src = item.doc;
                map = item.map;
                break;
            }
        }
        if (src == nullptr) {
            src = openSourceDocument(ctx, ref.source, password, &err);
            if (src == nullptr) {
                failed = true;
                break;
            }
            fz_try(ctx) { map = pdf_new_graft_map(ctx, dst); }
            fz_catch(ctx) {
                err = fz_caught_message(ctx);
                pdf_drop_document(ctx, src);
                failed = true;
                break;
            }
            srcCache.push_back({fsUtf8(ref.source), src, map});
        }

        int total = 0;
        fz_try(ctx) { total = pdf_count_pages(ctx, src); }
        fz_catch(ctx) {
            err = fz_caught_message(ctx);
            failed = true;
        }
        if (failed) break;
        if (ref.pageIndex < 0 || ref.pageIndex >= total) {
            err = pw::i18n::t("页码 ") + std::to_string(ref.pageIndex + 1) + pw::i18n::t(" 超出范围（") +
                  fsUtf8(ref.source.filename()) + pw::i18n::t(" 共 ") + std::to_string(total) + pw::i18n::t(" 页）");
            failed = true;
            break;
        }

        fz_try(ctx) {
            // 关键：同一个源文件共用一个 graft map，对象只拷一次并在页间复用。
            // 用 pdf_graft_page 逐页 graft 会每页各拷一份字体/图片，82 页能膨胀到 1.6 倍。
            pdf_graft_mapped_page(ctx, map, -1, src, ref.pageIndex);
            const int count = pdf_count_pages(ctx, dst);
            pdf_obj* pageobj = pdf_lookup_page_obj(ctx, dst, count - 1);
            applyPageEdits(ctx, dst, pageobj, ref);
        }
        fz_catch(ctx) {
            err = fz_caught_message(ctx);
            failed = true;
        }
    }

    if (!failed) {
        pdf_write_options opts = writeOptions();
        // graft 会给每页资源各留一份副本，不去重时 82 页能膨胀近一倍。
        // do_garbage: 1=回收, 2=重编号, 3=去重复（MuPDF 的语义，取最大值把三件事都做上）
        if (opts.do_garbage < 3) opts.do_garbage = 3;
        fz_try(ctx) { savePdfDocU8(ctx, dst, output, &opts); }
        fz_catch(ctx) {
            err = fz_caught_message(ctx);
            failed = true;
        }
    }

    for (auto& item : srcCache) {
        pdf_drop_graft_map(ctx, item.map);
        pdf_drop_document(ctx, item.doc);
    }
    pdf_drop_document(ctx, dst);

    if (failed) return Status::error(ErrorCode::IoError, err);
    return Status::success();
}

// 图片 -> PDF：图片作为 XObject 直接嵌入，不走重绘，像素无损
Status writeImagesAsPdf(fz_context* ctx, const std::vector<ImagePage>& images, const fs::path& output) {
    std::string err;
    pdf_document* dst = nullptr;
    fz_try(ctx) { dst = pdf_create_document(ctx); }
    fz_catch(ctx) { return Status::error(ErrorCode::IoError, fz_caught_message(ctx)); }

    bool failed = false;
    for (const ImagePage& item : images) {
        if (failed) break;

        fz_image* image = nullptr;
        fz_buffer* contents = nullptr;
        pdf_obj* imgobj = nullptr;
        pdf_obj* imName = nullptr;
        pdf_obj* xobjects = nullptr;
        pdf_obj* res = nullptr;
        pdf_obj* page = nullptr;

        fz_try(ctx) {
            image = loadImageU8(ctx, item.path);
            const double dpi = (item.dpi > 1.0) ? item.dpi : 96.0;
            const double wpt = image->w * 72.0 / dpi;
            const double hpt = image->h * 72.0 / dpi;

            double pageW = wpt;
            double pageH = hpt;
            double drawW = wpt;
            double drawH = hpt;
            if (item.fitA4) {
                const double kA4W = 595.0;
                const double kA4H = 842.0;
                pageW = kA4W;
                pageH = kA4H;
                const double s = std::min(kA4W / wpt, kA4H / hpt);
                drawW = wpt * s;
                drawH = hpt * s;
            }
            const double tx = (pageW - drawW) / 2.0;
            const double ty = (pageH - drawH) / 2.0;

            imgobj = pdf_add_image(ctx, dst, image);
            imName = pdf_new_name(ctx, "Im0");
            xobjects = pdf_new_dict(ctx, dst, 1);
            pdf_dict_put(ctx, xobjects, imName, imgobj);
            res = pdf_new_dict(ctx, dst, 1);
            pdf_dict_put(ctx, res, PDF_NAME(XObject), xobjects);

            contents = fz_new_buffer(ctx, 64);
            fz_append_printf(ctx, contents, "q %g 0 0 %g %g %g cm /Im0 Do Q", drawW, drawH, tx, ty);

            page = pdf_add_page(ctx, dst, fz_make_rect(0, 0, pageW, pageH), 0, res, contents);
            pdf_insert_page(ctx, dst, -1, page);
        }
        fz_always(ctx) {
            fz_drop_image(ctx, image);
            fz_drop_buffer(ctx, contents);
            pdf_drop_obj(ctx, page);
            pdf_drop_obj(ctx, res);
            pdf_drop_obj(ctx, xobjects);
            pdf_drop_obj(ctx, imName);
            pdf_drop_obj(ctx, imgobj);
        }
        fz_catch(ctx) {
            err = fz_caught_message(ctx);
            failed = true;
        }
    }

    if (!failed) {
        pdf_write_options opts = writeOptions();
        fz_try(ctx) { savePdfDocU8(ctx, dst, output, &opts); }
        fz_catch(ctx) {
            err = fz_caught_message(ctx);
            failed = true;
        }
    }
    pdf_drop_document(ctx, dst);

    if (failed) return Status::error(ErrorCode::IoError, err);
    return Status::success();
}

Result<DocumentMetadata> readMetadata(fz_context* ctx, const fs::path& path,
                                      const std::string& password) {
    std::string err;
    pdf_document* doc = openSourceDocument(ctx, path, password, &err);
    if (doc == nullptr) return Status::error(ErrorCode::IoError, err);

    DocumentMetadata meta;
    fz_try(ctx) {
        pdf_obj* info = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Info));
        if (info != nullptr) {
            auto text = [ctx, info](pdf_obj* key) -> std::string {
                const char* v = pdf_dict_get_text_string(ctx, info, key);
                return (v != nullptr) ? std::string(v) : std::string();
            };
            meta.title = text(PDF_NAME(Title));
            meta.author = text(PDF_NAME(Author));
            meta.subject = text(PDF_NAME(Subject));
            meta.keywords = text(PDF_NAME(Keywords));
            meta.creator = text(PDF_NAME(Creator));
            meta.producer = text(PDF_NAME(Producer));
        }
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
        pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::IoError, err);
    }
    pdf_drop_document(ctx, doc);
    return meta;
}

Status writeMetadata(fz_context* ctx, const fs::path& input, const fs::path& output,
                     const DocumentMetadata& meta, const std::string& password) {
    std::string err;
    pdf_document* doc = openSourceDocument(ctx, input, password, &err);
    if (doc == nullptr) return Status::error(ErrorCode::IoError, err);

    bool failed = false;
    fz_try(ctx) {
        pdf_obj* trailer = pdf_trailer(ctx, doc);
        pdf_obj* info = pdf_dict_get(ctx, trailer, PDF_NAME(Info));
        if (info == nullptr) {
            info = pdf_new_dict(ctx, doc, 8);
            pdf_dict_put(ctx, trailer, PDF_NAME(Info), info);
            pdf_drop_obj(ctx, info);
        }
        auto setText = [ctx, info](pdf_obj* key, const std::string& value) {
            if (value.empty()) {
                pdf_dict_del(ctx, info, key);
            } else {
                pdf_dict_put_text_string(ctx, info, key, value.c_str());
            }
        };
        setText(PDF_NAME(Title), meta.title);
        setText(PDF_NAME(Author), meta.author);
        setText(PDF_NAME(Subject), meta.subject);
        setText(PDF_NAME(Keywords), meta.keywords);
        setText(PDF_NAME(Creator), meta.creator);
        setText(PDF_NAME(Producer), meta.producer);

        pdf_write_options opts = writeOptions();
        savePdfDocU8(ctx, doc, output, &opts);
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
        failed = true;
    }
    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, err);
    return Status::success();
}

// 重新保存一份：加密 / 解密 / 压缩都走这里，差别只在 write options
Status resaveWithOptions(fz_context* ctx, const fs::path& input, const fs::path& output,
                         const std::string& password,
                         const std::function<void(pdf_write_options*)>& configure,
                         bool subsetFonts = false) {
    std::string err;
    pdf_document* doc = openSourceDocument(ctx, input, password, &err);
    if (doc == nullptr) return Status::error(ErrorCode::IoError, err);

    bool failed = false;
    fz_try(ctx) {
        if (subsetFonts) pdf_subset_fonts(ctx, doc, 0, nullptr);
        pdf_write_options opts = writeOptions();
        if (configure) configure(&opts);
        savePdfDocU8(ctx, doc, output, &opts);
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
        failed = true;
    }
    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, err);
    return Status::success();
}

// ---- 书签 / 目录（/Outlines）------------------------------------------
// 读：fz_load_outline 拿到整棵目录树，深度优先拍平成 (title, page, level) 的扁平列表。
//     内部跳转的 fz_location 换成 0 基页号再 +1 变成界面的 1 基页码；外链没有页码，记 0。
Result<std::vector<OutlineItem>> readOutline(fz_context* ctx, const fs::path& input,
                                             const std::string& password) {
    std::string err;
    pdf_document* doc = openSourceDocument(ctx, input, password, &err);
    if (doc == nullptr) return Status::error(ErrorCode::IoError, err);

    std::vector<OutlineItem> items;
    fz_outline* root = nullptr;
    bool failed = false;
    fz_try(ctx) {
        root = fz_load_outline(ctx, &doc->super);
        if (root != nullptr) {
            // 递归 lambda：同一层用 next 串起来，子项挂在 down 上
            std::function<void(fz_outline*, int)> walk = [&](fz_outline* node, int level) {
                for (fz_outline* cur = node; cur != nullptr; cur = cur->next) {
                    OutlineItem item;
                    item.title = cur->title != nullptr ? std::string(cur->title) : std::string();
                    item.level = level;
                    // fz_load_outline 已经把目标解析进 page（外链 / 无目标是 -1），
                    // 这里换成 0 基页号再 +1 变成界面的 1 基页码；解析不到就记 0
                    const int pageNo = fz_page_number_from_location(ctx, &doc->super, cur->page);
                    item.page = pageNo >= 0 ? pageNo + 1 : 0;
                    items.push_back(item);
                    if (cur->down != nullptr) walk(cur->down, level + 1);
                }
            };
            walk(root, 0);
        }
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
        failed = true;
    }
    if (root != nullptr) fz_drop_outline(ctx, root);
    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, err);
    return items;
}

// 写：outline iterator 先删光原有项，再按扁平列表逐项插入。
// 层级只做 ±1 的移动（跳级会被夹掉），因为迭代器只能 down 一层 / up 一层地走。
// insert 之后迭代器进入"追加"模式（下一条自动接在后面），所以往下钻之前要先 prev() 复位。
Status writeOutline(fz_context* ctx, const fs::path& input, const fs::path& output,
                    const std::vector<OutlineItem>& items, const std::string& password) {
    std::string err;
    pdf_document* doc = openSourceDocument(ctx, input, password, &err);
    if (doc == nullptr) return Status::error(ErrorCode::IoError, err);
    const int pageCount = pdf_count_pages(ctx, doc);

    fz_outline_iterator* iter = nullptr;
    bool failed = false;
    fz_try(ctx) {
        iter = pdf_new_outline_iterator(ctx, doc);

        // 1) 清掉原有目录。删完迭代器会停在"可以插入"的位置（空目录或 Outlines 根）
        while (fz_outline_iterator_item(ctx, iter) != nullptr) {
            if (fz_outline_iterator_delete(ctx, iter) < 0) break;
        }

        // 2) 逐项插入
        int level = 0;
        for (size_t i = 0; i < items.size(); ++i) {
            const OutlineItem& src = items[i];
            int want = src.level < 0 ? 0 : src.level;
            if (i == 0) want = 0;                        // 第一项只能是顶级
            else if (want > level + 1) want = level + 1;  // 不跳级

            while (level < want) {
                fz_outline_iterator_prev(ctx, iter); // 复位成"当前项"，否则 down 不生效
                if (fz_outline_iterator_down(ctx, iter) < 0) break;
                ++level;
            }
            while (level > want) {
                if (fz_outline_iterator_up(ctx, iter) < 0) break;
                fz_outline_iterator_next(ctx, iter); // 停到"父项之后可以继续追加"的位置
                --level;
            }

            std::string uri;
            if (src.page >= 1 && src.page <= pageCount) {
                uri = "#page=" + std::to_string(src.page);
            }
            fz_outline_item it{};
            it.title = const_cast<char*>(src.title.c_str());
            it.uri = uri.empty() ? nullptr : const_cast<char*>(uri.c_str());
            it.is_open = 1;
            fz_outline_iterator_insert(ctx, iter, &it);
        }

        pdf_write_options opts = writeOptions();
        savePdfDocU8(ctx, doc, output, &opts);
    }
    fz_catch(ctx) {
        err = fz_caught_message(ctx);
        failed = true;
    }
    if (iter != nullptr) fz_drop_outline_iterator(ctx, iter);
    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, err);
    return Status::success();
}

// ---- 文字水印的位置计算 ---------------------------------------------
// 全部在"显示空间"里算：x 向右、y 向下（pageCtm 已经把 /Rotate、CropBox 折进来），单位 pt。
// 每条水印就是一个基线起点 + 旋转角，最后统一塞进一个 fz_text 一次画完。
struct TextSpot {
    float x;
    float y;
    float angle;   // 度，0 = 水平
};

// 给定字号测量文字宽度（pt）：先按该字号摆一条，再用 fz_bound_text 取包围盒。
// 不用 fz_measure_string——它返回的矩阵在 CJK 字体上取不到可靠 advance。
float measureTextWidth(fz_context* ctx, fz_font* font, const std::string& text, float size) {
    float width = 0;
    fz_text* probe = nullptr;
    fz_try(ctx) {
        probe = fz_new_text(ctx);
        fz_show_string(ctx, probe, font, fz_scale(size, -size), text.c_str(), 0, 0, FZ_BIDI_LTR,
                       FZ_LANG_UNSET);
        fz_rect b = fz_bound_text(ctx, probe, nullptr, fz_identity);
        width = b.x1 - b.x0;
    }
    fz_catch(ctx) {
        if (probe != nullptr) fz_drop_text(ctx, probe);
        fz_rethrow(ctx);
    }
    fz_drop_text(ctx, probe);
    return width;
}

// 一条水印文字栅格化后的位图：字号相同的页共用一张，整份文档只嵌一份像素数据。
struct TextStampSpec {
    int key;          // 量化后的字号，用来判定能否复用
    pdf_obj* image;   // image XObject
    float w;          // 位图在页面上的宽度（pt）
    float h;          // 位图在页面上的高度（pt）
    float baseU;      // 文字基线起点在位图里的归一化坐标（0..1，y 向上）
    float baseV;
};

// 把一条水印文字渲染成透明底位图，再包成 image XObject。
// 斜向水印必须走这条路：MuPDF 渲染“文字矩阵里带旋转”的内容流时会把字号放大 2~3 倍
//（45° 时整页糊成一片色块），而图片的 cm 变换在所有阅读器（含 MuPDF 自己）结果一致。
pdf_obj* renderTextStamp(fz_context* ctx, pdf_document* doc, fz_font* font,
                         const std::string& text, float size, float textWidth, const float rgb[3],
                         float* outW, float* outH, float* outBaseU, float* outBaseV) {
    const float kSuper = 4.0f;                 // 超采样，放大看也不糊
    const float padX = size * 0.35f;
    const float padY = size * 0.28f;
    const float wPts = textWidth + padX * 2;
    const float hPts = size * 1.28f + padY * 2;

    pdf_obj* result = nullptr;
    fz_pixmap* pix = nullptr;
    fz_device* dev = nullptr;
    fz_text* txt = nullptr;
    fz_image* img = nullptr;

    fz_try(ctx) {
        fz_irect bb = fz_irect_from_rect(fz_make_rect(0, 0, wPts * kSuper, hPts * kSuper));
        pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), bb, nullptr, 1);
        // 全透明底：alpha=0，颜色铺白，缩放时边缘不会发黑
        for (int y = 0; y < pix->h; ++y) {
            unsigned char* p = pix->samples + static_cast<std::size_t>(y) * pix->stride;
            for (int x = 0; x < pix->w; ++x, p += pix->n) {
                p[0] = 255;
                p[1] = 255;
                p[2] = 255;
                if (pix->n > 3) p[3] = 0;
            }
        }
        dev = fz_new_draw_device(ctx, fz_scale(kSuper, kSuper), pix);
        txt = fz_new_text(ctx);
        // 基线落在位图里，左右各留 padX、字顶留 padY
        fz_matrix trm = fz_concat(fz_scale(size, -size), fz_translate(padX, size + padY));
        fz_show_string(ctx, txt, font, trm, text.c_str(), 0, 0, FZ_BIDI_LTR, FZ_LANG_UNSET);
        fz_fill_text(ctx, dev, txt, fz_identity, fz_device_rgb(ctx), rgb, 1.0f,
                     fz_default_color_params);
        fz_close_device(ctx, dev);
        fz_drop_device(ctx, dev);
        dev = nullptr;
        fz_drop_text(ctx, txt);
        txt = nullptr;
        img = fz_new_image_from_pixmap(ctx, pix, nullptr);
        result = pdf_add_image(ctx, doc, img);
    }
    fz_always(ctx) {
        if (txt != nullptr) fz_drop_text(ctx, txt);
        if (dev != nullptr) fz_drop_device(ctx, dev);
        if (img != nullptr) fz_drop_image(ctx, img);
        if (pix != nullptr) fz_drop_pixmap(ctx, pix);
    }
    fz_catch(ctx) { result = nullptr; }

    if (outW != nullptr) *outW = wPts;
    if (outH != nullptr) *outH = hPts;
    // 位图坐标系 y 向下，PDF 图片的单位正方形 y 向上，所以算归一化时把 y 翻过来
    if (outBaseU != nullptr) *outBaseU = (wPts > 0) ? (padX / wPts) : 0.0f;
    if (outBaseV != nullptr) *outBaseV = (hPts > 0) ? (1.0f - (padY + size) / hPts) : 0.0f;
    return result;
}

// 12 种摆放方式：九宫格单条 / 居中斜放 / 水平铺满 / 45° 斜向铺满。
std::vector<TextSpot> computeTextSpots(const std::string& position, fz_rect box, float textWidth,
                                       float size) {
    std::vector<TextSpot> spots;
    const float kSlope = 0.70710678f;   // sin/cos 45°

    const float x0 = box.x0;
    const float y0 = box.y0;
    const float w = box.x1 - box.x0;
    const float h = box.y1 - box.y0;
    const float padX = w * 0.06f;
    const float padY = h * 0.06f;

    const float left = x0 + padX;
    const float right = x0 + w - padX - textWidth;
    const float hcenter = x0 + (w - textWidth) * 0.5f;
    const float top = y0 + padY + size;              // 基线：顶边往下 padY，再加一个字高
    const float vmiddle = y0 + (h + size) * 0.5f;
    const float bottom = y0 + h - padY;

    auto put = [&spots](float x, float y, float angle) { spots.push_back({x, y, angle}); };

    if (position == "top-center") {
        put(hcenter, top, 0);
    } else if (position == "top-right") {
        put(right, top, 0);
    } else if (position == "middle-left") {
        put(left, vmiddle, 0);
    } else if (position == "center") {
        put(hcenter, vmiddle, 0);
    } else if (position == "middle-right") {
        put(right, vmiddle, 0);
    } else if (position == "bottom-left") {
        put(left, bottom, 0);
    } else if (position == "bottom-center") {
        put(hcenter, bottom, 0);
    } else if (position == "bottom-right") {
        put(right, bottom, 0);
    } else if (position == "center-diagonal") {
        // 让文字的中点落在页面中心：基线起点沿文字方向回退半个宽度
        put(x0 + w * 0.5f - textWidth * 0.5f * kSlope, y0 + h * 0.5f + textWidth * 0.5f * kSlope,
            -45.0f);
    } else if (position == "tile-horizontal") {
        const float stepX = textWidth * 1.5f + size * 0.5f;
        const float stepY = size * 3.0f;
        int guard = 0;
        for (float y = top; y <= y0 + h - padY * 0.4f && guard < 400; y += stepY) {
            for (float x = left; x <= x0 + w - padX * 0.4f && guard < 400; x += stepX) {
                put(x, y, 0);
                ++guard;
            }
        }
    } else if (position == "tile-diagonal") {
        // 文字方向 (kSlope, -kSlope)（往右上），行方向 (kSlope, kSlope)（垂直往右下）。
        // 斜排文字的"带厚"在垂直方向上是 (宽 + 字号) * sin45，行距取它的 1.45 倍才不会叠字。
        const float stepU = textWidth * 1.5f + size * 0.5f;
        const float stepV = (textWidth + size) * kSlope * 1.45f;
        const float cx = x0 + w * 0.5f;
        const float cy = y0 + h * 0.5f;
        const float reach = std::sqrt(w * w + h * h) * 0.5f + stepU * 2;
        const int nU = static_cast<int>(reach / stepU) + 1;
        const int nV = static_cast<int>(reach / stepV) + 1;
        int guard = 0;
        for (int iv = -nV; iv <= nV && guard < 400; ++iv) {
            for (int iu = -nU; iu <= nU && guard < 400; ++iu) {
                const float sx = cx + iu * stepU * kSlope + iv * stepV * kSlope;
                const float sy = cy - iu * stepU * kSlope + iv * stepV * kSlope;
                // 文字中点落在页面内才画，页外的大片格点直接跳过
                const float mx = sx + textWidth * 0.5f * kSlope;
                const float my = sy - textWidth * 0.5f * kSlope;
                if (mx < x0 - 2 || mx > x0 + w + 2 || my < y0 - 2 || my > y0 + h + 2) continue;
                put(sx, sy, -45.0f);
                ++guard;
            }
        }
    } else {
        // top-left，以及任何不认识的取值
        put(left, top, 0);
    }
    return spots;
}

// 水印：先把原页 graft 过来（矢量、字体、透明蒙版全部原样保留），
// 再把水印画成一条独立内容流追加到该页的 /Contents，资源并入 /Resources。
// 相比"整页重绘再蒸馏"，这条路径不会丢 image mask，也不改动原页内容。
Status writeWatermarked(fz_context* ctx, const fs::path& input, const fs::path& output,
                        const std::string& text, float opacity, const std::string& position) {
    char msg[512] = {0};
    bool failed = false;

    pdf_document* dst = nullptr;
    pdf_document* src = nullptr;
    pdf_graft_map* graft_map = nullptr;
    fz_font* font = nullptr;

    fz_try(ctx) { dst = pdf_create_document(ctx); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed || dst == nullptr) {
        if (dst != nullptr) pdf_drop_document(ctx, dst);
        return Status::error(ErrorCode::IoError, failed ? msg : pw::i18n::t("无法创建输出 PDF"));
    }

    fz_try(ctx) { src = openPdfDocU8(ctx, input); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed || src == nullptr) {
        if (src != nullptr) pdf_drop_document(ctx, src);
        pdf_drop_document(ctx, dst);
        return Status::error(ErrorCode::IoError, failed ? msg : pw::i18n::t("无法打开源 PDF"));
    }

    int total = 0;
    fz_try(ctx) {
        total = pdf_count_pages(ctx, src);
        // 共用一个 graft map：源页字体/图片只拷一次，避免每页各留一份（否则体积翻倍）
        graft_map = pdf_new_graft_map(ctx, dst);
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }

    if (!failed) {
        bool needsCjk = false;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (static_cast<unsigned char>(text[i]) >= 0x80) { needsCjk = true; break; }
        }
        if (needsCjk) {
            // 中文水印：base14（Helvetica）只覆盖 ASCII，直接画会变成空白/乱码。
            // 先试系统微软雅黑，再退回 MuPDF 内置 CJK 字体。
            fz_try(ctx) { font = fz_new_font_from_file(ctx, "PwCjk", "C:/Windows/Fonts/msyh.ttc", 0, 0); }
            fz_catch(ctx) { font = nullptr; }
            if (font == nullptr) {
                fz_try(ctx) { font = fz_new_cjk_font(ctx, FZ_ADOBE_GB); }
                fz_catch(ctx) { font = nullptr; }
            }
        }
        if (font == nullptr) {
            fz_try(ctx) { font = fz_new_base14_font(ctx, "Helvetica"); }
            fz_catch(ctx) { font = nullptr; }
        }
        if (font == nullptr) failed = true;
    }

    float color[3] = {0.85f, 0.15f, 0.15f};
    // 45° 水印的文字位图缓存：字号相同的页共用一张，整份文档只嵌一份像素数据
    std::vector<TextStampSpec> stamps;

    for (int i = 0; !failed && i < total; ++i) {
        pdf_obj* pageobj = nullptr;
        pdf_obj* res = nullptr;
        fz_buffer* buf = nullptr;
        fz_device* dev = nullptr;
        fz_text* txt = nullptr;
        fz_rect mediabox = fz_empty_rect;
        fz_rect dispbox = fz_empty_rect;   // 显示空间（含 /Rotate、CropBox，y 向下）
        fz_matrix pageCtm = fz_identity;

        // 1) graft 原页：内容、字体、透明蒙版原样搬过来
        fz_try(ctx) {
            pdf_graft_mapped_page(ctx, graft_map, -1, src, i);
            pageobj = pdf_lookup_page_obj(ctx, dst, i);
            pdf_page_obj_transform(ctx, pageobj, &mediabox, &pageCtm);
            dispbox = fz_transform_rect(mediabox, pageCtm);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (failed) break;

        if (fz_is_empty_rect(dispbox) || fz_is_infinite_rect(dispbox) ||
            dispbox.x1 - dispbox.x0 < 1 || dispbox.y1 - dispbox.y0 < 1) {
            mediabox = fz_make_rect(0, 0, 595, 842);
            dispbox = fz_make_rect(0, 0, 595, 842);
            pageCtm = fz_identity;
        }

        // 2) 把水印画进独立内容流。
        //    水平摆放用 pdf 设备写出真正的文字对象；45° 摆放改用位图（见 renderTextStamp）。
        fz_try(ctx) {
            float w = dispbox.x1 - dispbox.x0;
            float h = dispbox.y1 - dispbox.y0;
            float size = std::max(18.0f, std::min(w, h) * 0.08f);
            if (position == "tile-horizontal" || position == "tile-diagonal") {
                // 铺满时用更小的字号：字号若和单条一样大，一页要放几十条就叠成一片
                size = std::max(16.0f, std::min(w, h) * 0.055f);
            }
            const float tw = measureTextWidth(ctx, font, text, size);
            const std::vector<TextSpot> spots = computeTextSpots(position, dispbox, tw, size);

            bool allDiagonal = !spots.empty();
            for (const TextSpot& spot : spots) {
                if (std::fabs(spot.angle) <= 0.01f) {
                    allDiagonal = false;
                    break;
                }
            }

            if (allDiagonal) {
                // —— 45° 摆放：文字先栅格化成位图，再按图片水印的 cm 旋转贴上去 ——
                const int key = static_cast<int>(std::lround(size * 10.0f));
                const TextStampSpec* spec = nullptr;
                for (const TextStampSpec& s : stamps) {
                    if (s.key == key) {
                        spec = &s;
                        break;
                    }
                }
                if (spec == nullptr) {
                    TextStampSpec created{};
                    created.key = key;
                    created.image = renderTextStamp(ctx, dst, font, text, size, tw, color, &created.w,
                                                    &created.h, &created.baseU, &created.baseV);
                    if (created.image == nullptr) {
                        failed = true;
                    } else {
                        stamps.push_back(created);
                        spec = &stamps.back();
                    }
                }
                if (!failed && spec != nullptr) {
                    res = pdf_new_dict(ctx, dst, 2);
                    pdf_obj* xo = pdf_new_dict(ctx, dst, 1);                    pdf_dict_puts(ctx, xo, "PwTxt", spec->image);
                    pdf_dict_put_drop(ctx, res, PDF_NAME(XObject), xo);

                    pdf_obj* gstate = pdf_new_dict(ctx, dst, 1);
                    pdf_dict_put_real(ctx, gstate, PDF_NAME(ca), opacity);
                    pdf_obj* eg = pdf_new_dict(ctx, dst, 1);
                    pdf_dict_puts(ctx, eg, "GS0", gstate);
                    pdf_dict_put_drop(ctx, res, PDF_NAME(ExtGState), eg);
                    pdf_drop_obj(ctx, gstate);

                    buf = fz_new_buffer(ctx, 512);
                    const fz_matrix inv = fz_invert_matrix(pageCtm);
                    for (const TextSpot& spot : spots) {
                        const float rad = spot.angle * 3.14159265f / 180.0f;
                        const float c = std::cos(rad);
                        const float s = std::sin(rad);
                        // 显示空间 y 向下：图片 x 轴沿文字方向 (c, s)；y 轴取垂直的 (s, -c)。
                        // PDF 的图片单位正方形自带一次「行 0 在顶」的翻绕，(c, s)/(-s, c)
                        // 这组基把那次翻绕又翻了一遍，整行字就成镜像了——所以 y 轴要用
                        // (s, -c)，折回用户空间后行列式为正，字才是正的。
                        fz_matrix cmDisp = fz_make_matrix(spec->w * c, spec->w * s, spec->h * s,
                                                          -spec->h * c, 0, 0);
                        // 让位图里的文字基线起点正好落在这个 spot 上
                        const float ox = spec->baseU * spec->w * c + spec->baseV * spec->h * s;
                        const float oy = spec->baseU * spec->w * s - spec->baseV * spec->h * c;
                        cmDisp.e = spot.x - ox;
                        cmDisp.f = spot.y - oy;
                        // 折回页面用户空间（y 向上）后再写 cm，/Rotate 页面同样成立
                        const fz_matrix cmUser = fz_concat(cmDisp, inv);
                        fz_append_printf(ctx, buf,
                                         "q /GS0 gs %.4f %.4f %.4f %.4f %.4f %.4f cm /PwTxt Do Q\n",
                                         cmUser.a, cmUser.b, cmUser.c, cmUser.d, cmUser.e, cmUser.f);
                    }
                }
            } else {
                // 水平摆放：直接写 PDF 文字，可选中、可搜索，体积也小
                res = pdf_new_dict(ctx, dst, 2);
                buf = fz_new_buffer(ctx, 2048);
                dev = pdf_new_pdf_device(ctx, dst, pageCtm, res, buf);
                for (const TextSpot& spot : spots) {
                    // topctm 里含 y 翻转，文字矩阵的 y 要取负，否则水印会上下镜像
                    fz_matrix trm = fz_concat(fz_scale(size, -size), fz_translate(spot.x, spot.y));
                    // 一条文字一次 fill：pdf device 不再把多条合并成一条 TJ，
                    // 省得字距调整把相邻水印挤到一起
                    txt = fz_new_text(ctx);
                    fz_show_string(ctx, txt, font, trm, text.c_str(), 0, 0, FZ_BIDI_LTR,
                                   FZ_LANG_UNSET);
                    fz_fill_text(ctx, dev, txt, fz_identity, fz_device_rgb(ctx), color, opacity,
                                 fz_default_color_params);
                    fz_drop_text(ctx, txt);
                    txt = nullptr;
                }
                fz_close_device(ctx, dev);
            }
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (txt != nullptr) { fz_drop_text(ctx, txt); txt = nullptr; }
        if (dev != nullptr) { fz_drop_device(ctx, dev); dev = nullptr; }

        // 3) 把上面的内容流封成 Form XObject：它自带 /Resources，
        //    页面只需多一个 /XObject 引用，不会覆盖页面原有的 /Font、/ExtGState。
        if (!failed) {
            fz_try(ctx) {
                pdf_obj* form = pdf_new_dict(ctx, dst, 6);
                pdf_dict_put(ctx, form, PDF_NAME(Type), PDF_NAME(XObject));
                pdf_dict_put(ctx, form, PDF_NAME(Subtype), PDF_NAME(Form));
                pdf_obj* bbox = pdf_new_array(ctx, dst, 4);
                pdf_array_push_real(ctx, bbox, mediabox.x0);
                pdf_array_push_real(ctx, bbox, mediabox.y0);
                pdf_array_push_real(ctx, bbox, mediabox.x1);
                pdf_array_push_real(ctx, bbox, mediabox.y1);
                pdf_dict_put_drop(ctx, form, PDF_NAME(BBox), bbox);
                pdf_dict_put(ctx, form, PDF_NAME(Resources), res);

                // pdf_add_stream 的 obj 是流字典模板；form 的所有权仍在我们手里
                pdf_obj* xobj = pdf_add_stream(ctx, dst, buf, form, 1);
                pdf_drop_obj(ctx, form);

                // 页面资源里给 Form 取一个不冲突的名字
                pdf_obj* pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
                if (!pdf_is_dict(ctx, pres)) {
                    pres = pdf_new_dict(ctx, dst, 2);
                    pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Resources), pres);
                    pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
                }
                pdf_obj* pxo = pdf_dict_gets(ctx, pres, "XObject");
                if (!pdf_is_dict(ctx, pxo)) {
                    pdf_dict_put_drop(ctx, pres, PDF_NAME(XObject), pdf_new_dict(ctx, dst, 2));
                    pxo = pdf_dict_gets(ctx, pres, "XObject");
                }
                char name[32] = "PwWm";
                int suffix = 0;
                while (pdf_dict_gets(ctx, pxo, name) != nullptr) {
                    std::snprintf(name, sizeof(name), "PwWm%d", ++suffix);
                }
                pdf_dict_puts(ctx, pxo, name, xobj);
                pdf_drop_obj(ctx, xobj);

                // 原页内容常常留下未闭合的图形状态（PPT 导出的 PDF 很常见），
                // 水印若直接接在后面会继承残留的 CTM（表现为旋转/跑位）。
                // 用 q 把原内容包起来，Q 之后回到页面初始状态再画水印。
                std::string post = "Q\nq /" + std::string(name) + " Do Q\n";
                pdf_obj* preStream = addOpsStream(ctx, dst, "q\n");
                pdf_obj* wmStream = addOpsStream(ctx, dst, post);

                pdf_obj* contents = pdf_dict_get(ctx, pageobj, PDF_NAME(Contents));
                if (pdf_is_array(ctx, contents)) {
                    pdf_array_insert_drop(ctx, contents, preStream, 0);
                    pdf_array_push_drop(ctx, contents, wmStream);
                } else {
                    pdf_obj* arr = pdf_new_array(ctx, dst, 3);
                    pdf_array_push_drop(ctx, arr, preStream);
                    if (contents != nullptr) pdf_array_push(ctx, arr, contents);
                    pdf_array_push_drop(ctx, arr, wmStream);
                    pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Contents), arr);
                }
            }
            fz_catch(ctx) {
                std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
                failed = true;
            }
        }

        if (buf != nullptr) fz_drop_buffer(ctx, buf);
        if (res != nullptr) pdf_drop_obj(ctx, res);
    }

    if (font != nullptr) fz_drop_font(ctx, font);

    if (!failed) {
        // 水印用系统 CJK 字体（微软雅黑 ≈ 19 MB），MuPDF 默认整包嵌入。
        // 按文档里实际用到的字形做子集化，否则输出会比源文件大好几倍。
        fz_try(ctx) { pdf_subset_fonts(ctx, dst, 0, nullptr); }
        fz_catch(ctx) {
            // 子集化失败不影响正确性，只是体积偏大，这里不当作错误
        }
        pdf_write_options opts = writeOptions();
        fz_try(ctx) { savePdfDocU8(ctx, dst, output, &opts); }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    if (graft_map != nullptr) pdf_drop_graft_map(ctx, graft_map);
    pdf_drop_document(ctx, src);
    pdf_drop_document(ctx, dst);

    if (failed) return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : pw::i18n::t("水印写入失败"));
    return Status::success();
}

// ---------------------------------------------------------------------------
// OCR：把识别出来的词写成"不可见文字层"（文本渲染模式 3 Tr）
// ---------------------------------------------------------------------------

// UTF-8 → Unicode 码位。<oc 只服务 OCR 输出，遇到非法字节跳过即可。
std::vector<std::uint32_t> utf8Codepoints(const std::string& s) {
    std::vector<std::uint32_t> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::uint32_t cp = 0;
        std::size_t extra = 0;
        if (c < 0x80) {
            cp = c;
            extra = 0;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            extra = 3;
        } else {
            ++i;
            continue;
        }
        if (i + extra >= s.size()) break;
        for (std::size_t k = 1; k <= extra; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) {
                extra = 0;  // 截断的序列，按单字节处理
                break;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        out.push_back(cp);
        i += extra + 1;
    }
    return out;
}

// fz_pixmap → RGBA8888（和 renderPage 同一套合成规则：有 alpha 的按白底合成）
void pixmapToRgba(fz_pixmap* pix, RasterImage* out) {
    if (pix == nullptr || out == nullptr) return;
    int w = pix->w;
    int h = pix->h;
    int n = pix->n;
    int stride = pix->stride;
    out->reset(w, h);
    for (int y = 0; y < h; ++y) {
        const unsigned char* src =
            pix->samples + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride);
        unsigned char* dst =
            out->rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u;
        for (int x = 0; x < w; ++x) {
            if (n >= 4) {
                int a = src[3];
                dst[0] = static_cast<unsigned char>((src[0] * a + 255 * (255 - a)) / 255);
                dst[1] = static_cast<unsigned char>((src[1] * a + 255 * (255 - a)) / 255);
                dst[2] = static_cast<unsigned char>((src[2] * a + 255 * (255 - a)) / 255);
            } else if (n == 3) {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
            } else {
                dst[0] = dst[1] = dst[2] = src[0];
            }
            dst[3] = 255;
            src += n;
            dst += 4;
        }
    }
}

// 给 dst 的第 pageIndex 页追加一个只含文字层的 Form XObject。
// 关键点：Form 的 /Matrix 取 inv(pageCtm)∘[1 0 0 -1 0 H]，于是 form 内部可以直接用
// "显示空间"坐标（原点左上、y 向下），页面 /Rotate 90/180 也能落到正确位置。
// 返回写入的词数，0 表示这页没有可写的内容。
int writeOcrPageLayer(fz_context* ctx, pdf_document* dst, int pageIndex, const OcrPageResult& page,
                      fz_font* font, pdf_obj* fontRef) {
    char msg[512] = {0};
    bool failed = false;
    int written = 0;

    pdf_obj* pageobj = nullptr;
    pdf_obj* res = nullptr;
    pdf_obj* form = nullptr;
    fz_buffer* buf = nullptr;
    fz_rect mediabox = fz_empty_rect;
    fz_rect dispbox = fz_empty_rect;
    fz_matrix pageCtm = fz_identity;

    fz_try(ctx) {
        pageobj = pdf_lookup_page_obj(ctx, dst, pageIndex);
        pdf_page_obj_transform(ctx, pageobj, &mediabox, &pageCtm);
        dispbox = fz_transform_rect(mediabox, pageCtm);
        if (fz_is_empty_rect(dispbox) || fz_is_infinite_rect(dispbox)) {
            mediabox = fz_make_rect(0, 0, 595, 842);
            dispbox = mediabox;
            pageCtm = fz_identity;
        }

        const float dispW = float(dispbox.x1 - dispbox.x0);
        const float dispH = float(dispbox.y1 - dispbox.y0);

        res = pdf_new_dict(ctx, dst, 2);
        pdf_obj* fonts = pdf_new_dict(ctx, dst, 1);
        pdf_dict_puts(ctx, fonts, "PwOcr", fontRef);
        pdf_dict_put_drop(ctx, res, PDF_NAME(Font), fonts);

        buf = fz_new_buffer(ctx, 4096);
        for (const OcrLine& line : page.lines) {
            for (const OcrWord& word : line.words) {
                if (word.text.empty()) continue;
                const double size = std::max(1.0, double(word.y1 - word.y0));

                std::vector<int> gids;
                double naturalWidth = 0.0;
                for (std::uint32_t cp : utf8Codepoints(word.text)) {
                    int gid = 0;
                    fz_try(ctx) { gid = fz_encode_character(ctx, font, cp); }
                    fz_catch(ctx) { gid = 0; }
                    if (gid <= 0 || gid > 0xFFFF) continue;
                    gids.push_back(gid);
                    double adv = 0.0;
                    fz_try(ctx) { adv = fz_advance_glyph(ctx, font, gid, 0); }
                    fz_catch(ctx) { adv = 0.0; }
                    naturalWidth += adv * size;
                }
                if (gids.empty()) continue;

                // 用 Tz 把文字横向拉到 OCR 给的词框宽度，选中高亮才会落在字上
                const double bboxW = word.x1 - word.x0;
                double tz = (naturalWidth > 1.0 && bboxW > 1.0) ? (bboxW / naturalWidth) * 100.0 : 100.0;
                if (tz < 20.0) tz = 20.0;
                if (tz > 500.0) tz = 500.0;

                std::string hex;
                hex.reserve(gids.size() * 4 + 2);
                for (int gid : gids) {
                    char code[8];
                    std::snprintf(code, sizeof(code), "%04X", static_cast<unsigned>(gid));
                    hex += code;
                }

                // form 空间 y 向上，而显示空间 y 向下：基线 = H - (词底 - 0.25 字高)
                const double baseline = double(dispH) - (word.y1 - size * 0.25);
                fz_append_printf(ctx, buf,
                                 "BT /PwOcr %.3f Tf %.3f Tz 3 Tr 1 0 0 1 %.2f %.2f Tm <%s> Tj ET\n",
                                 size, tz, word.x0, baseline, hex.c_str());
                ++written;
            }
        }
        if (written == 0) fz_throw(ctx, FZ_ERROR_GENERIC, "no words");
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }

    if (!failed && written > 0) {
        fz_try(ctx) {
            form = pdf_new_dict(ctx, dst, 8);
            pdf_dict_put(ctx, form, PDF_NAME(Type), PDF_NAME(XObject));
            pdf_dict_put(ctx, form, PDF_NAME(Subtype), PDF_NAME(Form));
            pdf_obj* bbox = pdf_new_array(ctx, dst, 4);
            pdf_array_push_real(ctx, bbox, 0);
            pdf_array_push_real(ctx, bbox, 0);
            pdf_array_push_real(ctx, bbox, float(dispbox.x1 - dispbox.x0));
            pdf_array_push_real(ctx, bbox, float(dispbox.y1 - dispbox.y0));
            pdf_dict_put_drop(ctx, form, PDF_NAME(BBox), bbox);
            pdf_dict_put(ctx, form, PDF_NAME(Resources), res);

            // 显示空间 → 用户空间：先翻 y（form 里 y 向上），再套 inv(pageCtm)
            fz_matrix flip = fz_make_matrix(1, 0, 0, -1, 0, float(dispbox.y1 - dispbox.y0));
            fz_matrix inv = fz_invert_matrix(pageCtm);
            fz_matrix matrix = fz_concat(inv, flip);
            pdf_obj* mtx = pdf_new_array(ctx, dst, 6);
            pdf_array_push_real(ctx, mtx, matrix.a);
            pdf_array_push_real(ctx, mtx, matrix.b);
            pdf_array_push_real(ctx, mtx, matrix.c);
            pdf_array_push_real(ctx, mtx, matrix.d);
            pdf_array_push_real(ctx, mtx, matrix.e);
            pdf_array_push_real(ctx, mtx, matrix.f);
            pdf_dict_put_drop(ctx, form, PDF_NAME(Matrix), mtx);

            pdf_obj* xobj = pdf_add_stream(ctx, dst, buf, form, 1);

            // 页面资源里挂上文字层，再把调用追加到 /Contents 末尾
            pdf_obj* pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
            if (!pdf_is_dict(ctx, pres)) {
                pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Resources), pdf_new_dict(ctx, dst, 2));
                pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
            }
            pdf_obj* pxo = pdf_dict_gets(ctx, pres, "XObject");
            if (!pdf_is_dict(ctx, pxo)) {
                pdf_dict_put_drop(ctx, pres, PDF_NAME(XObject), pdf_new_dict(ctx, dst, 2));
                pxo = pdf_dict_gets(ctx, pres, "XObject");
            }
            char name[32] = "PwOcrLayer";
            int suffix = 0;
            while (pdf_dict_gets(ctx, pxo, name) != nullptr) {
                std::snprintf(name, sizeof(name), "PwOcrLayer%d", ++suffix);
            }
            pdf_dict_puts(ctx, pxo, name, xobj);
            pdf_drop_obj(ctx, xobj);

            // 原页内容可能留了未闭合的 q，先 Q 收尾再画我们的图层
            std::string post = "Q\nq /" + std::string(name) + " Do Q\n";
            pdf_obj* preStream = addOpsStream(ctx, dst, "q\n");
            pdf_obj* layerStream = addOpsStream(ctx, dst, post);
            pdf_obj* contents = pdf_dict_get(ctx, pageobj, PDF_NAME(Contents));
            if (pdf_is_array(ctx, contents)) {
                pdf_array_insert_drop(ctx, contents, preStream, 0);
                pdf_array_push_drop(ctx, contents, layerStream);
            } else {
                pdf_obj* arr = pdf_new_array(ctx, dst, 3);
                pdf_array_push_drop(ctx, arr, preStream);
                if (contents != nullptr) pdf_array_push(ctx, arr, contents);
                pdf_array_push_drop(ctx, arr, layerStream);
                pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Contents), arr);
            }
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    if (form != nullptr) pdf_drop_obj(ctx, form);
    if (res != nullptr) pdf_drop_obj(ctx, res);
    if (buf != nullptr) fz_drop_buffer(ctx, buf);
    return failed ? -1 : written;
}

// OCR 主流程：逐页渲染 → 识别 → （可选）graft 原页并把文字层写进去 → （可选）导出纯文本。
Status writeOcr(fz_context* ctx, const fs::path& input, const fs::path& outPdf,
                const fs::path& outTxt, const std::string& language, bool generatePdf,
                bool generateTxt, const std::string& password) {
    auto engine = makeOcrEngine();
    if (!engine) {
        return Status::error(ErrorCode::BackendMissing, ocrCapabilityReport());
    }

    char msg[512] = {0};
    bool failed = false;
    std::string allText;

    fz_document* srcDoc = nullptr;
    pdf_document* src = nullptr;
    pdf_document* dst = nullptr;
    pdf_graft_map* graftMap = nullptr;
    fz_font* font = nullptr;
    pdf_obj* fontRef = nullptr;
    int total = 0;

    fz_try(ctx) {
        srcDoc = openAnyDocU8(ctx, input);
        if (srcDoc == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("无法打开源 PDF"));
        if (fz_needs_password(ctx, srcDoc)) {
            if (password.empty()) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("文档已加密，需要密码"));
            if (!fz_authenticate_password(ctx, srcDoc, password.c_str())) {
                fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("文档已加密，密码错误"));
            }
        }
        src = pdf_specifics(ctx, srcDoc);
        if (src == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("源文件不是 PDF"));
        total = pdf_count_pages(ctx, src);

        if (generatePdf) {
            dst = pdf_create_document(ctx);
            graftMap = pdf_new_graft_map(ctx, dst);
            // 文字层要能装下中文：优先系统微软雅黑，失败退回 MuPDF 内置 CJK 字体
            fz_try(ctx) {
                font = fz_new_font_from_file(ctx, "PwOcrFont", "C:/Windows/Fonts/msyh.ttc", 0, 0);
            }
            fz_catch(ctx) {
                font = nullptr;
            }
            if (font == nullptr) {
                fz_try(ctx) { font = fz_new_cjk_font(ctx, FZ_ADOBE_GB); }
                fz_catch(ctx) { font = nullptr; }
            }
            if (font == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("找不到可用的中文字体（msyh.ttc / 内置 CJK）"));
            fontRef = pdf_add_cid_font(ctx, dst, font);
        }
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }

    for (int i = 0; !failed && i < total; ++i) {
        fz_page* pg = nullptr;
        fz_pixmap* pix = nullptr;
        float zoom = 1.0f;
        double dispWidthPt = 0.0;
        double dispHeightPt = 0.0;
        RasterImage raster;

        fz_try(ctx) {
            pg = fz_load_page(ctx, srcDoc, i);
            fz_rect bounds = fz_bound_page(ctx, pg);
            double wPt = double(bounds.x1 - bounds.x0);
            double hPt = double(bounds.y1 - bounds.y0);
            if (wPt < 1.0) wPt = 1.0;
            if (hPt < 1.0) hPt = 1.0;
            // 长边落到 2200px：扫描件 300dpi 大约就是这个量级，中文小字也够认
            const double longSide = std::max(wPt, hPt);
            zoom = float(std::clamp(2200.0 / longSide, 0.5, 8.0));
            fz_matrix ctm = fz_scale(zoom, zoom);
            pix = fz_new_pixmap_from_page(ctx, pg, ctm, fz_device_rgb(ctx), 0);
            if (pix == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("页面渲染失败"));
            pixmapToRgba(pix, &raster);
            dispWidthPt = double(pix->w) / double(zoom);
            dispHeightPt = double(pix->h) / double(zoom);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (pix != nullptr) fz_drop_pixmap(ctx, pix);
        if (pg != nullptr) fz_drop_page(ctx, pg);
        if (failed) break;

        OcrPageResult pageResult;
        pageResult.pageIndex = i;
        Status st = engine->recognize(raster, dispWidthPt, dispHeightPt, language, &pageResult);
        if (!st.ok()) {
            return st;
        }
        allText += pageResult.text;
        if (pageResult.text.empty()) allText.push_back('\n');

        if (generatePdf) {
            fz_try(ctx) {
                pdf_graft_mapped_page(ctx, graftMap, -1, src, i);
                if (writeOcrPageLayer(ctx, dst, i, pageResult, font, fontRef) < 0) {
                    fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("文字层写入失败"));
                }
            }
            fz_catch(ctx) {
                std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
                failed = true;
            }
        }
    }

    if (!failed && generatePdf && dst != nullptr) {
        fz_try(ctx) {
            // 文字层只用到少量字形，做一下子集化，否则会多背一个 19MB 字体
            fz_try(ctx) { pdf_subset_fonts(ctx, dst, 0, nullptr); }
            fz_catch(ctx) { /* 子集化失败只影响体积，不影响正确性 */ }
            pdf_write_options opts = writeOptions();
            savePdfDocU8(ctx, dst, outPdf, &opts);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    if (!failed && generateTxt && !outTxt.empty()) {
        #ifdef _WIN32
        std::ofstream ofs(fsPathLong(outTxt).wstring().c_str(), std::ios::binary | std::ios::trunc);
#else
        std::ofstream ofs(outTxt, std::ios::binary | std::ios::trunc);
#endif
        if (!ofs) {
            failed = true;
            std::snprintf(msg, sizeof(msg), pw::i18n::t("无法写入文本文件: %s"), fsUtf8(outTxt).c_str());
        } else {
            ofs.write(allText.data(), static_cast<std::streamsize>(allText.size()));
        }
    }

    if (fontRef != nullptr) pdf_drop_obj(ctx, fontRef);
    if (font != nullptr) fz_drop_font(ctx, font);
    if (graftMap != nullptr) pdf_drop_graft_map(ctx, graftMap);
    if (dst != nullptr) pdf_drop_document(ctx, dst);
    if (srcDoc != nullptr) fz_drop_document(ctx, srcDoc);

    if (failed) return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : pw::i18n::t("OCR 失败"));
    return Status::success();
}

// ---------------------------------------------------------------------------
// 编辑与批注：坐标换算 + 批注 / 超链接
// ---------------------------------------------------------------------------

// 页面 用户空间 ↔ 显示空间 的一对矩阵。显示空间原点在页面左上、y 向下，
// 界面上拖出来的框就是显示空间坐标，写进 PDF 前必须乘 inv。
struct PageTransform {
    fz_matrix ctm = fz_identity;   // 用户 → 显示
    fz_matrix inv = fz_identity;   // 显示 → 用户
    fz_rect mediabox = fz_empty_rect;
    fz_rect dispbox = fz_empty_rect;
};

PageTransform pageTransform(fz_context* ctx, pdf_obj* pageobj) {
    PageTransform t;
    pdf_page_obj_transform(ctx, pageobj, &t.mediabox, &t.ctm);
    t.dispbox = fz_transform_rect(t.mediabox, t.ctm);
    if (fz_is_empty_rect(t.dispbox) || fz_is_infinite_rect(t.dispbox)) {
        t.mediabox = fz_make_rect(0, 0, 595, 842);
        t.ctm = fz_identity;
        t.dispbox = t.mediabox;
    }
    t.inv = fz_invert_matrix(t.ctm);
    return t;
}

fz_rect rectToUser(const PageTransform& t, const RectD& r) {
    fz_point a = fz_transform_point(fz_make_point(r.x0, r.y0), t.inv);
    fz_point b = fz_transform_point(fz_make_point(r.x1, r.y1), t.inv);
    return fz_rect_from_quad(
        fz_make_quad(a.x, a.y, b.x, a.y, a.x, b.y, b.x, b.y));
}

fz_quad quadFromDisp(const PageTransform& t, const RectD& r) {
    fz_point ul = fz_transform_point(fz_make_point(r.x0, r.y0), t.inv);
    fz_point ur = fz_transform_point(fz_make_point(r.x1, r.y0), t.inv);
    fz_point ll = fz_transform_point(fz_make_point(r.x0, r.y1), t.inv);
    fz_point lr = fz_transform_point(fz_make_point(r.x1, r.y1), t.inv);
    return fz_make_quad(ul.x, ul.y, ur.x, ur.y, ll.x, ll.y, lr.x, lr.y);
}

// "#RRGGBB" → 0..1 的三个分量；空串返回 false（调用方用默认色）
bool parseColorHex(const std::string& hex, float out[3]) {
    std::string s = hex;
    if (!s.empty() && s[0] == '#') s.erase(s.begin());
    if (s.size() != 6) return false;
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    int v[6];
    for (int i = 0; i < 6; ++i) {
        v[i] = hexVal(s[static_cast<std::size_t>(i)]);
        if (v[i] < 0) return false;
    }
    out[0] = float((v[0] << 4) | v[1]) / 255.0f;
    out[1] = float((v[2] << 4) | v[3]) / 255.0f;
    out[2] = float((v[4] << 4) | v[5]) / 255.0f;
    return true;
}

// 把文字转成 UTF-16BE 的 hex 串。批注外观与替换文字层都用 pdf_add_cjk_font 建的
// “非嵌入 UTF16 CID 字体”，编码就是 UTF-16 码点，不再需要查 glyph id：
// 好处是不往 PDF 里塞 19MB 的字体程序，体积零增量；代价是显示依赖阅读器自带 CJK 字体
// （MuPDF 内置、Acrobat 通常也有）。
std::string utf16HexOf(const std::string& text) {
    std::string hex;
    hex.reserve(text.size() * 4);
    for (std::uint32_t cp : utf8Codepoints(text)) {
        if (cp >= 0x10000) {
            const std::uint32_t v = cp - 0x10000;
            const std::uint32_t hi = 0xD800 + (v >> 10);
            const std::uint32_t lo = 0xDC00 + (v & 0x3FF);
            char code[16];
            std::snprintf(code, sizeof(code), "%04X%04X", static_cast<unsigned>(hi),
                          static_cast<unsigned>(lo));
            hex += code;
        } else {
            char code[8];
            std::snprintf(code, sizeof(code), "%04X", static_cast<unsigned>(cp));
            hex += code;
        }
    }
    return hex;
}

// 粗略估宽（CJK 一个字 = size，ASCII 约 0.55*size）：只用于折行与 Tz 拉伸
double estTextWidth(const std::string& text, double size) {
    double w = 0.0;
    for (std::uint32_t cp : utf8Codepoints(text)) {
        // 0.62 是实测值：MuPDF 内置 CJK 字体里 ASCII 字宽约 0.62em，
        // 用 0.55 会低估宽度，压新文字时溢出到后面的字上。
        w += (cp >= 0x2E80 || cp == 0x3000) ? size : size * 0.62;
    }
    return w;
}

// ---------------------------------------------------------------------------
// 批注外观
//
// MuPDF 的批注几何 API（Rect / QuadPoints / L / InkList）吃的是「页面显示空间」
// 坐标（原点左上、y 向下），内部自己乘 page_ctm 换成用户空间；所以几何一律传显示坐标。
//
// 但外观流（/AP）不一样：它和页面内容一样活在 PDF 用户空间（y 向上），
// BBox 与内容都必须是用户空间绝对坐标，Matrix 用单位矩阵——这也是 MuPDF 自己
// 合成外观（pdf_write_square_appearance 等）的做法。两者混用会导致内容和 BBox
// 不在同一坐标系，批注被整块裁掉、页面上什么都看不到。
// ---------------------------------------------------------------------------

// 把一段内容流挂成批注的 /AP /N。bbox 与内容都是用户空间坐标。
bool setAnnotAppearanceStream(fz_context* ctx, pdf_document* doc, pdf_annot* annot,
                              const fz_rect& bbox, pdf_obj* res, fz_buffer* content) {
    bool ok = true;
    fz_try(ctx) {
        pdf_set_annot_appearance(ctx, annot, "N", nullptr, fz_identity, bbox, res, content);
    }
    fz_catch(ctx) { ok = false; }
    return ok;
}

// 一张铺满 bbox 的图片外观（图片左下角贴 bbox 左下角）。
bool setAnnotAppearanceWithImage(fz_context* ctx, pdf_document* doc, pdf_annot* annot,
                                 const fz_rect& bbox, pdf_obj* imgRef) {
    if (imgRef == nullptr) return false;
    const float w = std::max(1.0f, bbox.x1 - bbox.x0);
    const float h = std::max(1.0f, bbox.y1 - bbox.y0);

    pdf_obj* res = nullptr;
    fz_buffer* content = nullptr;
    bool ok = true;
    fz_try(ctx) {
        res = pdf_new_dict(ctx, doc, 2);
        pdf_obj* xobjs = pdf_new_dict(ctx, doc, 1);
        pdf_dict_puts(ctx, xobjs, "PwImg", imgRef);
        pdf_dict_put_drop(ctx, res, PDF_NAME(XObject), xobjs);

        content = fz_new_buffer(ctx, 128);
        fz_append_printf(ctx, content, "q %.4f 0 0 %.4f %.4f %.4f cm /PwImg Do Q\n", w, h,
                         bbox.x0, bbox.y0);
        pdf_set_annot_appearance(ctx, annot, "N", nullptr, fz_identity, bbox, res, content);
    }
    fz_always(ctx) { fz_drop_buffer(ctx, content); }
    fz_catch(ctx) { ok = false; }
    if (res != nullptr) pdf_drop_obj(ctx, res);
    return ok;
}

// 把文字渲染成一张位图当外观。为什么不用 PDF 文字：非嵌入 CJK 字体在部分阅读器里
// 画不出来，嵌入字体又会让文件背十几 MB；渲染成图后中文一定能显示。
// bg 为空表示透明底（印章用），否则铺这个底色（文本框用）。
pdf_obj* makeTextAnnotImage(fz_context* ctx, pdf_document* doc, const fz_rect& ur,
                            const std::vector<std::string>& lines, double size,
                            const float color[3], const float* bg) {
    const double wPt = std::max(1.0, static_cast<double>(ur.x1 - ur.x0));
    const double hPt = std::max(1.0, static_cast<double>(ur.y1 - ur.y0));
    double scale = 4.0;
    if (wPt * scale > 2400.0) scale = 2400.0 / wPt;
    if (hPt * scale > 2400.0) scale = std::min(scale, 2400.0 / hPt);
    if (scale < 1.0) scale = 1.0;

    const int pw = std::max(1, static_cast<int>(wPt * scale + 0.5));
    const int ph = std::max(1, static_cast<int>(hPt * scale + 0.5));

    pdf_obj* imgRef = nullptr;
    fz_pixmap* pm = nullptr;
    fz_pixmap* alpha = nullptr;
    fz_device* dev = nullptr;
    fz_text* text = nullptr;
    fz_image* img = nullptr;
    fz_image* mask = nullptr;
    fz_font* font = nullptr;
    fz_path* bgPath = nullptr;

    fz_try(ctx) {
        font = fz_new_cjk_font(ctx, FZ_ADOBE_GB);
        pm = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), fz_make_irect(0, 0, pw, ph),
                                     nullptr, bg == nullptr ? 1 : 0);
        if (bg == nullptr) {
            fz_clear_pixmap(ctx, pm);  // 透明底
        } else {
            fz_clear_pixmap_with_value(ctx, pm, 255);
        }

        dev = fz_new_draw_device(ctx, fz_identity, pm);
        if (bg != nullptr) {
            bgPath = fz_new_path(ctx);
            fz_moveto(ctx, bgPath, 0, 0);
            fz_lineto(ctx, bgPath, static_cast<float>(pw), 0);
            fz_lineto(ctx, bgPath, static_cast<float>(pw), static_cast<float>(ph));
            fz_lineto(ctx, bgPath, 0, static_cast<float>(ph));
            fz_closepath(ctx, bgPath);
            fz_fill_path(ctx, dev, bgPath, 0, fz_identity, fz_device_rgb(ctx), bg, 1.0f,
                         fz_default_color_params);
        }

        text = fz_new_text(ctx);
        const double padX = size * 0.25;
        const double padY = size * 0.2;
        const double lineHeight = size * 1.25;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const double baseline = padY + size * 0.85 + static_cast<double>(i) * lineHeight;
            if (baseline > hPt - padY * 0.5) break;
            const float em = static_cast<float>(scale * size);
            // 文本矩阵的 y 取负：show_string 按「y 向上」摆字形，而这张 pixmap 是 y 向下
            // （第 0 行在最上面），正 y 写进去字会上下镜像，读起来就是倒的。
            fz_matrix trm = fz_make_matrix(em, 0, 0, -em, static_cast<float>(padX * scale),
                                           static_cast<float>(baseline * scale));
            fz_show_string(ctx, text, font, trm, lines[i].c_str(), 0, 0, FZ_BIDI_LTR,
                           FZ_LANG_UNSET);
        }
        fz_fill_text(ctx, dev, text, fz_identity, fz_device_rgb(ctx), color, 1.0f,
                     fz_default_color_params);
        fz_close_device(ctx, dev);

        if (bg == nullptr) {
            alpha = fz_new_pixmap_from_alpha_channel(ctx, pm);
            mask = fz_new_image_from_pixmap(ctx, alpha, nullptr);
            img = fz_new_image_from_pixmap(ctx, pm, mask);
        } else {
            img = fz_new_image_from_pixmap(ctx, pm, nullptr);
        }
        imgRef = pdf_add_image(ctx, doc, img);
    }
    fz_always(ctx) {
        fz_drop_path(ctx, bgPath);
        fz_drop_image(ctx, img);
        fz_drop_image(ctx, mask);
        fz_drop_text(ctx, text);
        fz_drop_device(ctx, dev);
        fz_drop_pixmap(ctx, alpha);
        fz_drop_pixmap(ctx, pm);
        fz_drop_font(ctx, font);
    }
    fz_catch(ctx) { imgRef = nullptr; }
    return imgRef;
}

// 标准图章名 → 章面上显示的文字（跟随界面语言）。自定义名原样返回。
std::string stampDisplayText(const std::string& stampName) {
    if (stampName.empty()) return std::string();
    struct Pair {
        const char* name;
        const char* zh;
    };
    static const Pair kPairs[] = {
        {"Approved", "已批准"},          {"Experimental", "实验性"},
        {"NotApproved", "未批准"},       {"AsIs", "原样"},
        {"Expired", "已过期"},           {"NotForPublicRelease", "不对外"},
        {"Confidential", "机密"},        {"Final", "最终版"},
        {"Sold", "已售出"},              {"Departmental", "部门"},
        {"ForComment", "待批"},          {"TopSecret", "绝密"},
        {"Draft", "草稿"},               {"ForPublicRelease", "可公开"},
    };
    for (const Pair& p : kPairs) {
        if (stampName == p.name) return pw::i18n::t(p.zh);
    }
    return stampName;
}

// 印章外观：双线边框 + 居中文字，透明底（叠在原文上不挡字）。
pdf_obj* makeStampAnnotImage(fz_context* ctx, pdf_document* doc, const fz_rect& ur,
                             const std::string& text, const float color[3]) {
    const double wPt = std::max(1.0, static_cast<double>(ur.x1 - ur.x0));
    const double hPt = std::max(1.0, static_cast<double>(ur.y1 - ur.y0));
    double scale = 4.0;
    if (wPt * scale > 2000.0) scale = 2000.0 / wPt;
    if (hPt * scale > 2000.0) scale = std::min(scale, 2000.0 / hPt);
    if (scale < 1.0) scale = 1.0;

    const int pw = std::max(2, static_cast<int>(wPt * scale + 0.5));
    const int ph = std::max(2, static_cast<int>(hPt * scale + 0.5));

    pdf_obj* imgRef = nullptr;
    fz_pixmap* pm = nullptr;
    fz_pixmap* alpha = nullptr;
    fz_device* dev = nullptr;
    fz_text* txt = nullptr;
    fz_path* path = nullptr;
    fz_stroke_state* stroke = nullptr;
    fz_image* img = nullptr;
    fz_image* mask = nullptr;
    fz_font* font = nullptr;

    fz_try(ctx) {
        font = fz_new_cjk_font(ctx, FZ_ADOBE_GB);
        pm = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), fz_make_irect(0, 0, pw, ph),
                                     nullptr, 1);
        fz_clear_pixmap(ctx, pm);
        dev = fz_new_draw_device(ctx, fz_identity, pm);
        stroke = fz_new_stroke_state(ctx);

        const float m = static_cast<float>(2.0 * scale);
        const float edge = static_cast<float>(pw) - m;
        const float bottom = static_cast<float>(ph) - m;

        path = fz_new_path(ctx);
        fz_moveto(ctx, path, m, m);
        fz_lineto(ctx, path, edge, m);
        fz_lineto(ctx, path, edge, bottom);
        fz_lineto(ctx, path, m, bottom);
        fz_closepath(ctx, path);
        stroke->linewidth = static_cast<float>(std::max(1.0, 1.4 * scale));
        stroke->linejoin = FZ_LINEJOIN_MITER;
        fz_stroke_path(ctx, dev, path, stroke, fz_identity, fz_device_rgb(ctx), color, 1.0f,
                       fz_default_color_params);
        fz_drop_path(ctx, path);
        path = nullptr;

        const float m2 = static_cast<float>(2.0 * scale) + static_cast<float>(2.2 * scale);
        path = fz_new_path(ctx);
        fz_moveto(ctx, path, m2, m2);
        fz_lineto(ctx, path, static_cast<float>(pw) - m2, m2);
        fz_lineto(ctx, path, static_cast<float>(pw) - m2, static_cast<float>(ph) - m2);
        fz_lineto(ctx, path, m2, static_cast<float>(ph) - m2);
        fz_closepath(ctx, path);
        stroke->linewidth = static_cast<float>(std::max(0.7, 0.6 * scale));
        fz_stroke_path(ctx, dev, path, stroke, fz_identity, fz_device_rgb(ctx), color, 1.0f,
                       fz_default_color_params);

        if (!text.empty()) {
            const double unitW = std::max(1.0, estTextWidth(text, 1.0));
            double sizePx = std::min(ph * 0.52, (pw - 6.5 * scale) / unitW);
            if (sizePx < 7.0 * scale) sizePx = std::min(ph * 0.6, 7.0 * scale);
            if (sizePx < 1.0) sizePx = 1.0;
            const double textW = unitW * sizePx;
            const double x = (pw - textW) / 2.0;
            // 字形往下挂（矩阵 y 取负），基线要上移半个字高才对得上框中心
            const double baseline = (ph - sizePx * 0.72) / 2.0;

            txt = fz_new_text(ctx);
            fz_matrix trm = fz_make_matrix(static_cast<float>(sizePx), 0, 0,
                                           static_cast<float>(-sizePx),
                                           static_cast<float>(x),
                                           static_cast<float>(baseline));
            fz_show_string(ctx, txt, font, trm, text.c_str(), 0, 0, FZ_BIDI_LTR, FZ_LANG_UNSET);
            fz_fill_text(ctx, dev, txt, fz_identity, fz_device_rgb(ctx), color, 1.0f,
                         fz_default_color_params);
        }
        fz_close_device(ctx, dev);

        alpha = fz_new_pixmap_from_alpha_channel(ctx, pm);
        mask = fz_new_image_from_pixmap(ctx, alpha, nullptr);
        img = fz_new_image_from_pixmap(ctx, pm, mask);
        imgRef = pdf_add_image(ctx, doc, img);
    }
    fz_always(ctx) {
        fz_drop_stroke_state(ctx, stroke);
        fz_drop_path(ctx, path);
        fz_drop_image(ctx, img);
        fz_drop_image(ctx, mask);
        fz_drop_text(ctx, txt);
        fz_drop_device(ctx, dev);
        fz_drop_pixmap(ctx, alpha);
        fz_drop_pixmap(ctx, pm);
        fz_drop_font(ctx, font);
    }
    fz_catch(ctx) { imgRef = nullptr; }
    return imgRef;
}

// 矢量形状（矩形 / 圆形 / 线条）的内容流。坐标是用户空间绝对坐标（y 向上），
// 与 BBox 同一坐标系。
fz_buffer* buildShapeContent(fz_context* ctx, AnnotKind kind, const fz_rect& ur,
                             const float stroke[3], bool hasFill, const float fill[3],
                             double borderWidth, fz_point a, fz_point b) {
    fz_buffer* buf = fz_new_buffer(ctx, 256);
    const double w = std::max(0.5, static_cast<double>(ur.x1 - ur.x0));
    const double h = std::max(0.5, static_cast<double>(ur.y1 - ur.y0));
    const double lw = borderWidth > 0.0 ? borderWidth : (kind == AnnotKind::Line ? 2.0 : 1.5);
    const double inset = std::min(lw * 0.5, std::min(w, h) * 0.45);

    fz_append_printf(ctx, buf, "q\n");
    if (kind == AnnotKind::Square) {
        const double x = ur.x0 + inset;
        const double y = ur.y0 + inset;
        const double bw = w - 2 * inset;
        const double bh = h - 2 * inset;
        if (hasFill) {
            fz_append_printf(ctx, buf, "%.4f %.4f %.4f rg\n", fill[0], fill[1], fill[2]);
            fz_append_printf(ctx, buf, "%.3f %.3f %.3f %.3f re f\n", x, y, bw, bh);
        }
        fz_append_printf(ctx, buf, "%.4f %.4f %.4f RG\n%.3f w\n0 J\n", stroke[0], stroke[1],
                         stroke[2], lw);
        fz_append_printf(ctx, buf, "%.3f %.3f %.3f %.3f re S\n", x, y, bw, bh);
    } else if (kind == AnnotKind::Circle) {
        const double cx = ur.x0 + w / 2.0;
        const double cy = ur.y0 + h / 2.0;
        const double rx = std::max(0.5, w / 2.0 - inset);
        const double ry = std::max(0.5, h / 2.0 - inset);
        const double k = 0.5522847498;
        char path[512];
        std::snprintf(path, sizeof(path),
                      "%.3f %.3f m\n"
                      "%.3f %.3f %.3f %.3f %.3f %.3f c\n"
                      "%.3f %.3f %.3f %.3f %.3f %.3f c\n"
                      "%.3f %.3f %.3f %.3f %.3f %.3f c\n"
                      "%.3f %.3f %.3f %.3f %.3f %.3f c\nh\n",
                      cx + rx, cy, cx + rx, cy + ry * k, cx + rx * k, cy + ry, cx, cy + ry,
                      cx - rx * k, cy + ry, cx - rx, cy + ry * k, cx - rx, cy, cx - rx,
                      cy - ry * k, cx - rx * k, cy - ry, cx, cy - ry, cx + rx * k, cy - ry,
                      cx + rx, cy - ry * k, cx + rx, cy);
        if (hasFill) {
            fz_append_printf(ctx, buf, "%.4f %.4f %.4f rg\n%s f\n", fill[0], fill[1], fill[2],
                             path);
        }
        fz_append_printf(ctx, buf, "%.4f %.4f %.4f RG\n%.3f w\n1 J\n%s S\n", stroke[0],
                         stroke[1], stroke[2], lw, path);
    } else if (kind == AnnotKind::Line) {
        fz_append_printf(ctx, buf, "%.4f %.4f %.4f RG\n%.3f w\n1 J\n1 j\n", stroke[0],
                         stroke[1], stroke[2], lw);
        fz_append_printf(ctx, buf, "%.3f %.3f m %.3f %.3f l S\n", a.x, a.y, b.x, b.y);
    }
    fz_append_printf(ctx, buf, "Q\n");
    return buf;
}

// 把「矩形 / 圆形 / 线条」的外观写进批注。
bool applyShapeAppearance(fz_context* ctx, pdf_document* doc, pdf_annot* annot, AnnotKind kind,
                          const fz_rect& ur, const float stroke[3], bool hasFill,
                          const float fill[3], double borderWidth, fz_point a, fz_point b) {
    pdf_obj* res = nullptr;
    fz_buffer* buf = nullptr;
    bool ok = true;
    fz_try(ctx) {
        res = pdf_new_dict(ctx, doc, 0);
        buf = buildShapeContent(ctx, kind, ur, stroke, hasFill, fill, borderWidth, a, b);
    }
    fz_catch(ctx) { ok = false; }
    if (ok) ok = setAnnotAppearanceStream(ctx, doc, annot, ur, res, buf);
    if (res != nullptr) pdf_drop_obj(ctx, res);
    fz_drop_buffer(ctx, buf);
    return ok;
}

// Line 不在 MuPDF 的 rect_subtypes 里，pdf_set_annot_rect 会直接抛异常，
// pdf_set_annot_line 也只写 /L 不写 /Rect。/Rect 缺失时 pdf_annot_transform
// 拿不到落位框，整条外观流会被丢掉，页面什么都看不见——这里直接补写 /Rect。
void setLineAnnotRect(fz_context* ctx, pdf_annot* annot, const fz_rect& userBox) {
    pdf_dict_put_rect(ctx, pdf_annot_obj(ctx, annot), PDF_NAME(Rect), userBox);
    pdf_dirty_annot(ctx, annot);
}

// 文本框外观：文字按框宽折行，渲染成图。
bool applyFreeTextAppearance(fz_context* ctx, pdf_document* doc, pdf_annot* annot,
                             const fz_rect& ur, const std::string& body,
                             const float color[3], const float* bg) {
    const double boxW = std::max(1.0, static_cast<double>(ur.x1 - ur.x0));
    const double boxH = std::max(1.0, static_cast<double>(ur.y1 - ur.y0));
    double size = std::max(6.0, std::min(24.0, boxH * 0.9));
    const double padX = size * 0.25;
    const double maxWidth = std::max(size, boxW - 4 * padX);

    std::vector<std::string> lines;
    std::string line;
    double lineWidth = 0.0;
    for (std::uint32_t cp : utf8Codepoints(body)) {
        if (cp == '\n' || cp == '\r') {
            lines.push_back(line);
            line.clear();
            lineWidth = 0.0;
            continue;
        }
        const double adv = (cp >= 0x2E80) ? size : size * 0.62;
        if (lineWidth + adv > maxWidth && !line.empty()) {
            lines.push_back(line);
            line.clear();
            lineWidth = 0.0;
        }
        appendUtf8(&line, static_cast<int>(cp));
        lineWidth += adv;
    }
    if (!line.empty()) lines.push_back(line);

    pdf_obj* imgRef = nullptr;
    bool ok = true;
    fz_try(ctx) { imgRef = makeTextAnnotImage(ctx, doc, ur, lines, size, color, bg); }
    fz_catch(ctx) { imgRef = nullptr; }
    if (imgRef != nullptr) {
        ok = setAnnotAppearanceWithImage(ctx, doc, annot, ur, imgRef);
        pdf_drop_obj(ctx, imgRef);
    } else {
        ok = false;
    }
    return ok;
}

// 印章外观：优先用调用方给的图片，其次用已有的外观图片（改大小时不重新读盘），
// 最后才按章面文字现画一张。
bool applyStampAppearance(fz_context* ctx, pdf_document* doc, pdf_annot* annot,
                          const fz_rect& ur, const std::string& text, const float stroke[3],
                          pdf_obj* imageRef) {
    pdf_obj* imgRef = imageRef;
    bool own = false;
    bool ok = true;
    if (imgRef == nullptr && !text.empty()) {
        fz_try(ctx) { imgRef = makeStampAnnotImage(ctx, doc, ur, text, stroke); }
        fz_catch(ctx) { imgRef = nullptr; }
        own = imgRef != nullptr;
    }
    if (imgRef != nullptr) {
        ok = setAnnotAppearanceWithImage(ctx, doc, annot, ur, imgRef);
        if (own) pdf_drop_obj(ctx, imgRef);
    } else {
        ok = false;
    }
    return ok;
}

// 颜色：n=0（未设置）返回空串；1/3/4 分量都转成 #RRGGBB。
std::string colorHexFromAnnot(int n, const float c[4]) {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    if (n == 1) {
        r = g = b = c[0];
    } else if (n == 3) {
        r = c[0];
        g = c[1];
        b = c[2];
    } else if (n == 4) {
        const float k = c[3];
        r = (1.0f - c[0]) * (1.0f - k);
        g = (1.0f - c[1]) * (1.0f - k);
        b = (1.0f - c[2]) * (1.0f - k);
    } else {
        return std::string();
    }
    const int ri = static_cast<int>(std::lround(std::max(0.0f, std::min(1.0f, r)) * 255.0f));
    const int gi = static_cast<int>(std::lround(std::max(0.0f, std::min(1.0f, g)) * 255.0f));
    const int bi = static_cast<int>(std::lround(std::max(0.0f, std::min(1.0f, b)) * 255.0f));
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", ri, gi, bi);
    return std::string(buf);
}

bool kindToPdf(AnnotKind kind, enum pdf_annot_type* outType) {
    switch (kind) {
        case AnnotKind::Highlight: *outType = PDF_ANNOT_HIGHLIGHT; return true;
        case AnnotKind::Underline: *outType = PDF_ANNOT_UNDERLINE; return true;
        case AnnotKind::StrikeOut: *outType = PDF_ANNOT_STRIKE_OUT; return true;
        case AnnotKind::Squiggly: *outType = PDF_ANNOT_SQUIGGLY; return true;
        case AnnotKind::Note: *outType = PDF_ANNOT_TEXT; return true;
        case AnnotKind::FreeText: *outType = PDF_ANNOT_FREE_TEXT; return true;
        case AnnotKind::Ink: *outType = PDF_ANNOT_INK; return true;
        case AnnotKind::Square: *outType = PDF_ANNOT_SQUARE; return true;
        case AnnotKind::Circle: *outType = PDF_ANNOT_CIRCLE; return true;
        case AnnotKind::Line: *outType = PDF_ANNOT_LINE; return true;
        case AnnotKind::Stamp: *outType = PDF_ANNOT_STAMP; return true;
        default: return false;
    }
}

AnnotKind kindFromPdf(enum pdf_annot_type type) {
    switch (type) {
        case PDF_ANNOT_HIGHLIGHT: return AnnotKind::Highlight;
        case PDF_ANNOT_UNDERLINE: return AnnotKind::Underline;
        case PDF_ANNOT_STRIKE_OUT: return AnnotKind::StrikeOut;
        case PDF_ANNOT_SQUIGGLY: return AnnotKind::Squiggly;
        case PDF_ANNOT_TEXT: return AnnotKind::Note;
        case PDF_ANNOT_FREE_TEXT: return AnnotKind::FreeText;
        case PDF_ANNOT_INK: return AnnotKind::Ink;
        case PDF_ANNOT_SQUARE: return AnnotKind::Square;
        case PDF_ANNOT_CIRCLE: return AnnotKind::Circle;
        case PDF_ANNOT_LINE: return AnnotKind::Line;
        case PDF_ANNOT_STAMP: return AnnotKind::Stamp;
        default: return AnnotKind::Unknown;
    }
}

bool isMarkupKind(AnnotKind kind) {
    return kind == AnnotKind::Highlight || kind == AnnotKind::Underline ||
           kind == AnnotKind::StrikeOut || kind == AnnotKind::Squiggly;
}

RectD rectFromFzNorm(const fz_rect& r) {
    RectD out;
    out.x0 = r.x0;
    out.y0 = r.y0;
    out.x1 = r.x1;
    out.y1 = r.y1;
    if (out.x1 < out.x0) std::swap(out.x0, out.x1);
    if (out.y1 < out.y0) std::swap(out.y0, out.y1);
    return out;
}

fz_rect fzRectFromDisp(const RectD& r) {
    return fz_make_rect(static_cast<float>(std::min(r.x0, r.x1)),
                        static_cast<float>(std::min(r.y0, r.y1)),
                        static_cast<float>(std::max(r.x0, r.x1)),
                        static_cast<float>(std::max(r.y0, r.y1)));
}

fz_point pointToUser(const PageTransform& t, double x, double y) {
    return fz_transform_point(fz_make_point(static_cast<float>(x), static_cast<float>(y)), t.inv);
}

// 读一条批注的当前状态（坐标统一换成显示空间）。
// 读不出来的字段保持默认值；不会因为某个字段缺失而整条失败。
AnnotInfo readAnnotInfo(fz_context* ctx, pdf_annot* annot, int pageIndex) {
    AnnotInfo info;
    info.page = pageIndex;
    info.id = pdf_to_num(ctx, pdf_annot_obj(ctx, annot));
    info.kind = kindFromPdf(pdf_annot_type(ctx, annot));

    // pdf_bound_annot 返回的就是显示空间矩形（内部已经乘过 page_ctm）
    info.rect = rectFromFzNorm(pdf_bound_annot(ctx, annot));
    if (pdf_annot_has_rect(ctx, annot)) {
        // 能直接改框的类型（矩形/圆形/文本框/印章/便签）读设计框：它不含 /RD 外扩，
        // 和新建时传进来的坐标一套，UI 改一次再存才不会越改越大。
        info.rect = rectFromFzNorm(pdf_annot_rect(ctx, annot));
    }

    const char* contents = pdf_annot_contents(ctx, annot);
    if (contents != nullptr) info.text = contents;
    const char* author = pdf_annot_author(ctx, annot);
    if (author != nullptr) info.author = author;
    info.opacity = pdf_annot_opacity(ctx, annot);
    // 印章、便签这些没有 /BS，直接问线宽会抛异常
    info.borderWidth = pdf_annot_has_border(ctx, annot) ? pdf_annot_border_width(ctx, annot) : 0.0;

    int n = 0;
    float c[4] = {0, 0, 0, 0};
    pdf_annot_color(ctx, annot, &n, c);
    info.colorHex = colorHexFromAnnot(n, c);
    if (pdf_annot_has_interior_color(ctx, annot)) {
        n = 0;
        pdf_annot_interior_color(ctx, annot, &n, c);
        info.fillColorHex = colorHexFromAnnot(n, c);
    }

    if (info.kind == AnnotKind::Line && pdf_annot_has_line(ctx, annot)) {
        fz_point a = fz_make_point(0, 0);
        fz_point bb = fz_make_point(0, 0);
        pdf_annot_line(ctx, annot, &a, &bb);
        info.lineStart = PointD{a.x, a.y};
        info.lineEnd = PointD{bb.x, bb.y};
    }

    if (info.kind == AnnotKind::Stamp) {
        pdf_obj* name = pdf_dict_get(ctx, pdf_annot_obj(ctx, annot), PDF_NAME(Name));
        if (pdf_is_string(ctx, name)) info.stampName = pdf_to_text_string(ctx, name);
    }

    if (info.kind == AnnotKind::Ink && pdf_annot_has_ink_list(ctx, annot)) {
        const int strokes = pdf_annot_ink_list_count(ctx, annot);
        for (int i = 0; i < strokes; ++i) {
            const int count = pdf_annot_ink_list_stroke_count(ctx, annot, i);
            std::vector<PointD> path;
            path.reserve(static_cast<std::size_t>(std::max(0, count)));
            for (int k = 0; k < count; ++k) {
                fz_point p = pdf_annot_ink_list_stroke_vertex(ctx, annot, i, k);
                path.push_back(PointD{p.x, p.y});
            }
            if (!path.empty()) info.inkPaths.push_back(std::move(path));
        }
    }
    return info;
}

// 按对象号找批注；找到时 *outPage 保持加载状态，调用方负责 pdf_drop_page。
pdf_annot* findAnnotById(fz_context* ctx, pdf_document* doc, int id, int* pageIndexOut,
                         pdf_page** outPage) {
    *outPage = nullptr;
    if (pageIndexOut != nullptr) *pageIndexOut = -1;
    if (id <= 0) return nullptr;
    const int pageCount = pdf_count_pages(ctx, doc);
    for (int i = 0; i < pageCount; ++i) {
        pdf_page* page = nullptr;
        pdf_annot* hit = nullptr;
        fz_try(ctx) {
            page = pdf_load_page(ctx, doc, i);
            for (pdf_annot* a = pdf_first_annot(ctx, page); a != nullptr;
                 a = pdf_next_annot(ctx, a)) {
                if (pdf_to_num(ctx, pdf_annot_obj(ctx, a)) == id) {
                    hit = a;
                    break;
                }
            }
        }
        fz_catch(ctx) {
            if (page != nullptr) pdf_drop_page(ctx, page);
            fz_rethrow(ctx);
        }
        if (hit != nullptr) {
            *outPage = page;
            if (pageIndexOut != nullptr) *pageIndexOut = i;
            return hit;
        }
        if (page != nullptr) pdf_drop_page(ctx, page);
    }
    return nullptr;
}

// 取批注现有外观里的图片资源（印章改大小时复用，不重新读盘）。
pdf_obj* stampImageFromAppearance(fz_context* ctx, pdf_annot* annot) {
    pdf_obj* ap = pdf_dict_get(ctx, pdf_annot_obj(ctx, annot), PDF_NAME(AP));
    pdf_obj* normal = pdf_dict_get(ctx, ap, PDF_NAME(N));
    pdf_obj* res = pdf_dict_get(ctx, normal, PDF_NAME(Resources));
    pdf_obj* xobjs = pdf_dict_get(ctx, res, PDF_NAME(XObject));
    pdf_obj* img = pdf_dict_gets(ctx, xobjs, "PwImg");
    return pdf_is_stream(ctx, img) ? img : nullptr;
}

// 新建批注的主流程：打开源 → 逐条加批注 → 另存。原页内容不改，批注是叠加对象。
Status writeAnnots(fz_context* ctx, const fs::path& input, const fs::path& output,
                   const std::vector<AnnotSpec>& annots, const std::string& password) {
    if (annots.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有要添加的批注"));

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;

    fz_try(ctx) {
        doc = openPdfDocU8(ctx, input);
        if (doc == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("无法打开源 PDF"));
        std::string why;
        if (!authenticatePdf(ctx, doc, password, &why)) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "%s", why.c_str());
        }
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) {
        if (doc != nullptr) pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::IoError, msg);
    }

    const int pageCount = pdf_count_pages(ctx, doc);
    for (const AnnotSpec& spec : annots) {
        if (failed) break;
        if (spec.page < 0 || spec.page >= pageCount) {
            std::snprintf(msg, sizeof(msg), pw::i18n::t("第 %d 页越界（共 %d 页）"), spec.page + 1,
                          pageCount);
            failed = true;
            break;
        }
        if (spec.kind == AnnotKind::Unknown) {
            std::snprintf(msg, sizeof(msg), "%s", pw::i18n::t("不支持的批注类型"));
            failed = true;
            break;
        }

        RectD rect = spec.rect;
        if (rect.x1 < rect.x0) std::swap(rect.x0, rect.x1);
        if (rect.y1 < rect.y0) std::swap(rect.y0, rect.y1);

        // 线条允许只给两个端点；此时 Rect 由端点撑出来
        PointD lineA = spec.lineStart;
        PointD lineB = spec.lineEnd;
        if (spec.kind == AnnotKind::Line) {
            const bool noEnds = lineA.x == 0.0 && lineA.y == 0.0 && lineB.x == 0.0 &&
                                lineB.y == 0.0;
            if (noEnds) {
                lineA = PointD{rect.x0, rect.y0};
                lineB = PointD{rect.x1, rect.y1};
            }
            const double lw = spec.borderWidth > 0.0 ? spec.borderWidth : 2.0;
            RectD box;
            box.x0 = std::min(lineA.x, lineB.x) - lw;
            box.y0 = std::min(lineA.y, lineB.y) - lw;
            box.x1 = std::max(lineA.x, lineB.x) + lw;
            box.y1 = std::max(lineA.y, lineB.y) + lw;
            rect = box;
        }

        const bool needRect = spec.kind != AnnotKind::Ink && spec.kind != AnnotKind::Note;
        if (needRect && rect.empty()) {
            std::snprintf(msg, sizeof(msg), pw::i18n::t("第 %d 页批注区域为空"), spec.page + 1);
            failed = true;
            break;
        }

        pdf_page* page = nullptr;
        bool skipUpdate = false;
        fz_try(ctx) {
            page = pdf_load_page(ctx, doc, spec.page);
            // 几何 API 吃显示坐标；外观流要用户坐标，两套都准备好
            const fz_rect urDisp = fz_make_rect(
                static_cast<float>(rect.x0), static_cast<float>(rect.y0),
                static_cast<float>(rect.x1), static_cast<float>(rect.y1));
            const PageTransform t = pageTransform(ctx, pdf_lookup_page_obj(ctx, doc, spec.page));
            const fz_rect ur = rectToUser(t, rect);

            enum pdf_annot_type type = PDF_ANNOT_HIGHLIGHT;
            if (!kindToPdf(spec.kind, &type)) {
                fz_throw(ctx, FZ_ERROR_ARGUMENT, "%s", pw::i18n::t("不支持的批注类型"));
            }
            pdf_annot* annot = pdf_create_annot(ctx, page, type);

            // 颜色：没给就用各类的默认色
            float color[3] = {0.878f, 0.192f, 0.192f};  // #E03131
            if (spec.kind == AnnotKind::Highlight) {
                color[0] = 1.0f;
                color[1] = 0.83f;
                color[2] = 0.0f;
            }
            const bool hasColor = !spec.colorHex.empty() && parseColorHex(spec.colorHex, color);
            (void)hasColor;
            float fill[3] = {1.0f, 1.0f, 1.0f};
            const bool hasFill =
                !spec.fillColorHex.empty() && parseColorHex(spec.fillColorHex, fill);

            if (pdf_annot_has_rect(ctx, annot)) {
                pdf_set_annot_rect(ctx, annot, urDisp);
            }

            if (isMarkupKind(spec.kind)) {
                fz_quad q = fz_make_quad(urDisp.x0, urDisp.y0, urDisp.x1, urDisp.y0, urDisp.x0, urDisp.y1, urDisp.x1, urDisp.y1);
                pdf_set_annot_quad_points(ctx, annot, 1, &q);
                pdf_set_annot_color(ctx, annot, 3, color);
            } else if (spec.kind == AnnotKind::Note) {
                pdf_set_annot_contents(ctx, annot, spec.text.c_str());
                pdf_set_annot_icon_name(ctx, annot, "Comment");
                pdf_set_annot_color(ctx, annot, 3, color);
            } else if (spec.kind == AnnotKind::Ink) {
                std::vector<int> counts;
                std::vector<fz_point> pts;
                for (const auto& path : spec.inkPaths) {
                    if (path.size() < 2) continue;
                    counts.push_back(static_cast<int>(path.size()));
                    for (const PointD& p : path) {
                        pts.push_back(
                            fz_make_point(static_cast<float>(p.x), static_cast<float>(p.y)));
                    }
                }
                if (!counts.empty()) {
                    pdf_set_annot_ink_list(ctx, annot, static_cast<int>(counts.size()),
                                           counts.data(), pts.data());
                }
                pdf_set_annot_color(ctx, annot, 3, color);
                pdf_set_annot_border_width(ctx, annot,
                                           static_cast<float>(spec.borderWidth > 0.0
                                                                  ? spec.borderWidth
                                                                  : 1.5));
            } else if (spec.kind == AnnotKind::FreeText) {
                const float* bg = hasFill ? fill : nullptr;
                if (!applyFreeTextAppearance(ctx, doc, annot, ur, spec.text, color, bg)) {
                    pdf_set_annot_default_appearance(ctx, annot, "Helv", 12.0f, 3, color);
                } else {
                    skipUpdate = true;
                }
                pdf_set_annot_contents(ctx, annot, spec.text.c_str());
                pdf_set_annot_color(ctx, annot, 3, color);
            } else if (spec.kind == AnnotKind::Square || spec.kind == AnnotKind::Circle) {
                pdf_set_annot_color(ctx, annot, 3, color);
                if (pdf_annot_has_interior_color(ctx, annot) && hasFill) {
                    pdf_set_annot_interior_color(ctx, annot, 3, fill);
                }
                pdf_set_annot_border_width(ctx, annot,
                                           static_cast<float>(spec.borderWidth > 0.0
                                                                  ? spec.borderWidth
                                                                  : 1.5));
                skipUpdate = applyShapeAppearance(ctx, doc, annot, spec.kind, ur, color, hasFill,
                                                  fill, spec.borderWidth,
                                                  fz_make_point(0, 0), fz_make_point(0, 0));
            } else if (spec.kind == AnnotKind::Line) {
                fz_point a = fz_make_point(static_cast<float>(lineA.x),
                                           static_cast<float>(lineA.y));
                fz_point b = fz_make_point(static_cast<float>(lineB.x),
                                           static_cast<float>(lineB.y));
                pdf_set_annot_color(ctx, annot, 3, color);
                pdf_set_annot_border_width(ctx, annot,
                                           static_cast<float>(spec.borderWidth > 0.0
                                                                  ? spec.borderWidth
                                                                  : 2.0));
                pdf_set_annot_line(ctx, annot, a, b);
                skipUpdate = applyShapeAppearance(
                    ctx, doc, annot, spec.kind, ur, color, false, fill, spec.borderWidth,
                    pointToUser(t, lineA.x, lineA.y), pointToUser(t, lineB.x, lineB.y));
                setLineAnnotRect(ctx, annot, ur);
            } else if (spec.kind == AnnotKind::Stamp) {
                std::string standard = normalizeStampName(spec.stampName);
                if (!standard.empty()) {
                    pdf_set_annot_icon_name(ctx, annot, standard.c_str());
                }
                std::string displayText =
                    standard.empty() ? (spec.stampName.empty() ? spec.text : spec.stampName)
                                     : stampDisplayText(standard);
                pdf_set_annot_contents(ctx, annot, displayText.c_str());
                pdf_set_annot_color(ctx, annot, 3, color);

                pdf_obj* imgRef = nullptr;
                bool own = false;
                if (!spec.stampImage.empty()) {
                    fz_image* image = nullptr;
                    fz_try(ctx) { image = loadImageU8(ctx, spec.stampImage); }
                    fz_catch(ctx) { image = nullptr; }
                    if (image != nullptr) {
                        fz_try(ctx) { imgRef = pdf_add_image(ctx, doc, image); }
                        fz_catch(ctx) { imgRef = nullptr; }
                        fz_drop_image(ctx, image);
                        own = imgRef != nullptr;
                    }
                    if (imgRef == nullptr) {
                        fz_throw(ctx, FZ_ERROR_GENERIC, "%s",
                                 pw::i18n::t("印章图片读不出来"));
                    }
                }
                skipUpdate = applyStampAppearance(ctx, doc, annot, ur, displayText, color, imgRef);
                if (own) pdf_drop_obj(ctx, imgRef);
                if (!skipUpdate && !displayText.empty()) {
                    skipUpdate = applyStampAppearance(ctx, doc, annot, ur, displayText, color,
                                                      nullptr);
                }
            }

            // 除便签/文本框/印章外，标记类批注的 /Contents 是批注注释文字，
            // 新建时带了文字就一并写进去，列表里才看得到。
            if (!spec.text.empty() && spec.kind != AnnotKind::Note &&
                spec.kind != AnnotKind::FreeText && spec.kind != AnnotKind::Stamp) {
                pdf_set_annot_contents(ctx, annot, spec.text.c_str());
            }
            if (spec.opacity >= 0.0 && spec.opacity <= 1.0) {
                pdf_set_annot_opacity(ctx, annot, static_cast<float>(spec.opacity));
            }
            pdf_set_annot_author(ctx, annot, spec.author.empty() ? "JianxPdf" : spec.author.c_str());
            if (!skipUpdate) pdf_update_annot(ctx, annot);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (page != nullptr) pdf_drop_page(ctx, page);
    }

    if (!failed) {
        fz_try(ctx) {
            // 不要在这里调 pdf_subset_fonts：批注用的是“非嵌入 CJK 字体”，
            // 子集化反而会把它（约 19MB 的内置字体程序）整块嵌进产物里。
            pdf_write_options opts = writeOptions();
            savePdfDocU8(ctx, doc, output, &opts);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    pdf_drop_document(ctx, doc);

    if (failed) return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : pw::i18n::t("添加批注失败"));
    return Status::success();
}

// 列出批注。
Result<std::vector<AnnotInfo>> listAnnots(fz_context* ctx, const fs::path& input, int page,
                                          const std::string& password) {
    std::vector<AnnotInfo> out;
    pdf_document* doc = nullptr;
    char msg[512] = {0};
    bool failed = false;

    fz_try(ctx) {
        doc = openPdfDocU8(ctx, input);
        if (doc == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("无法打开源 PDF"));
        std::string why;
        if (!authenticatePdf(ctx, doc, password, &why)) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "%s", why.c_str());
        }
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) {
        if (doc != nullptr) pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::IoError, msg);
    }

    const int pageCount = pdf_count_pages(ctx, doc);
    if (page >= pageCount) {
        pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::InvalidArgument,
                             pw::i18n::t("页码超出文档范围"));
    }
    const int first = page < 0 ? 0 : page;
    const int last = page < 0 ? pageCount - 1 : page;

    for (int i = first; i <= last && !failed; ++i) {
        pdf_page* pg = nullptr;
        fz_try(ctx) {
            pg = pdf_load_page(ctx, doc, i);
            pdf_obj* pageobj = pdf_lookup_page_obj(ctx, doc, i);
            PageTransform t = pageTransform(ctx, pageobj);
            for (pdf_annot* a = pdf_first_annot(ctx, pg); a != nullptr; a = pdf_next_annot(ctx, a)) {
                const enum pdf_annot_type type = pdf_annot_type(ctx, a);
                // 链接、表单、弹窗不是用户说的“批注”，列出来只会把列表搅乱
                if (type == PDF_ANNOT_LINK || type == PDF_ANNOT_WIDGET || type == PDF_ANNOT_POPUP ||
                    type == PDF_ANNOT_REDACT) {
                    continue;
                }
                out.push_back(readAnnotInfo(ctx, a, i));
            }
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (pg != nullptr) pdf_drop_page(ctx, pg);
    }

    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, msg);
    return out;
}

// 修改批注。
Status updateAnnots(fz_context* ctx, const fs::path& input, const fs::path& output,
                    const std::vector<AnnotEdit>& edits, const std::string& password) {
    if (edits.empty()) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有要修改的批注"));
    }

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;

    fz_try(ctx) {
        doc = openPdfDocU8(ctx, input);
        if (doc == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("无法打开源 PDF"));
        std::string why;
        if (!authenticatePdf(ctx, doc, password, &why)) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "%s", why.c_str());
        }
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) {
        if (doc != nullptr) pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::IoError, msg);
    }

    int matched = 0;
    for (const AnnotEdit& edit : edits) {
        if (failed) break;
        if (edit.id <= 0) continue;

        pdf_page* page = nullptr;
        fz_try(ctx) {
            int pageIndex = -1;
            pdf_annot* annot = findAnnotById(ctx, doc, edit.id, &pageIndex, &page);
            // 找不到就跳过：调用方可能拿着旧列表连续改，不该整批失败
            if (annot != nullptr && pageIndex >= 0) {
                ++matched;
                const PageTransform t =
                    pageTransform(ctx, pdf_lookup_page_obj(ctx, doc, pageIndex));
                AnnotInfo info = readAnnotInfo(ctx, annot, pageIndex);

                // 合并新状态：没 set 的字段沿用原值
                RectD rect = info.rect;
                if (edit.rectSet) {
                    rect = edit.rect;
                    if (rect.x1 < rect.x0) std::swap(rect.x0, rect.x1);
                    if (rect.y1 < rect.y0) std::swap(rect.y0, rect.y1);
                }
                const std::string text = edit.textSet ? edit.text : info.text;
                const std::string colorHex = edit.colorSet ? edit.colorHex : info.colorHex;
                const std::string fillHex = edit.fillColorSet ? edit.fillColorHex : info.fillColorHex;
                const std::string stampName = edit.stampNameSet ? edit.stampName : info.stampName;
                const double opacity = edit.opacitySet ? edit.opacity : info.opacity;
                const double border =
                    edit.borderWidthSet ? edit.borderWidth : info.borderWidth;
                PointD la = info.lineStart;
                PointD lb = info.lineEnd;
                if (edit.lineSet) {
                    la = edit.lineStart;
                    lb = edit.lineEnd;
                } else if (info.kind == AnnotKind::Line && edit.rectSet && !info.rect.empty()) {
                    // 只改框时把端点按比例跟到新框里
                    const double sx = rect.width() / std::max(0.5, info.rect.width());
                    const double sy = rect.height() / std::max(0.5, info.rect.height());
                    la.x = rect.x0 + (la.x - info.rect.x0) * sx;
                    la.y = rect.y0 + (la.y - info.rect.y0) * sy;
                    lb.x = rect.x0 + (lb.x - info.rect.x0) * sx;
                    lb.y = rect.y0 + (lb.y - info.rect.y0) * sy;
                }

                float c[3] = {0.878f, 0.192f, 0.192f};
                if (!colorHex.empty()) parseColorHex(colorHex, c);
                float fill[3] = {1.0f, 1.0f, 1.0f};
                const bool hasFill = !fillHex.empty() && parseColorHex(fillHex, fill);
                // fill_set 但给了空串 = 明确要求去掉填充，铺白顶掉
                const bool clearFill = edit.fillColorSet && fillHex.empty();

                // ---- 写回 PDF 字典 ----
                if (pdf_annot_has_rect(ctx, annot)) {
                    pdf_set_annot_rect(ctx, annot, fzRectFromDisp(rect));
                }
                if (isMarkupKind(info.kind)) {
                    fz_quad q = [&] { const fz_rect dr = fzRectFromDisp(rect); return fz_make_quad(dr.x0, dr.y0, dr.x1, dr.y0, dr.x0, dr.y1, dr.x1, dr.y1); }();
                    pdf_set_annot_quad_points(ctx, annot, 1, &q);
                }
                if (info.kind == AnnotKind::Ink && edit.rectSet && !info.rect.empty() &&
                    !info.inkPaths.empty()) {
                    const double sx = rect.width() / std::max(0.5, info.rect.width());
                    const double sy = rect.height() / std::max(0.5, info.rect.height());
                    std::vector<int> counts;
                    std::vector<fz_point> pts;
                    for (const auto& path : info.inkPaths) {
                        if (path.size() < 2) continue;
                        counts.push_back(static_cast<int>(path.size()));
                        for (const PointD& p : path) {
                            const double nx = rect.x0 + (p.x - info.rect.x0) * sx;
                            const double ny = rect.y0 + (p.y - info.rect.y0) * sy;
                            pts.push_back(fz_make_point(static_cast<float>(nx), static_cast<float>(ny)));
                        }
                    }
                    if (!counts.empty()) {
                        pdf_set_annot_ink_list(ctx, annot, static_cast<int>(counts.size()),
                                               counts.data(), pts.data());
                    }
                }
                if (info.kind == AnnotKind::Line) {
                    pdf_set_annot_line(ctx, annot, fz_make_point(static_cast<float>(la.x), static_cast<float>(la.y)),
                                       fz_make_point(static_cast<float>(lb.x), static_cast<float>(lb.y)));
                }

                pdf_set_annot_color(ctx, annot, 3, c);
                if (pdf_annot_has_interior_color(ctx, annot) && (hasFill || clearFill)) {
                    pdf_set_annot_interior_color(ctx, annot, 3, fill);
                }
                if (pdf_annot_has_border(ctx, annot)) {
                    pdf_set_annot_border_width(
                        ctx, annot,
                        static_cast<float>(border > 0.0
                                               ? border
                                               : (info.kind == AnnotKind::Line ? 2.0 : 1.5)));
                }
                // /Contents 是 PDF 里通用的“批注文字”，任何类型都能改：
                // 标记类（高亮/下划线/删除线/波浪线）用它存批注注释，方形/圆形/线条同此。
                if (edit.textSet && info.kind != AnnotKind::Stamp) {
                    pdf_set_annot_contents(ctx, annot, text.c_str());
                }
                if (info.kind == AnnotKind::Stamp) {
                    const std::string standard = normalizeStampName(stampName);
                    if (!standard.empty()) {
                        pdf_set_annot_icon_name(ctx, annot, standard.c_str());
                    }
                    if (edit.textSet) {
                        pdf_set_annot_contents(ctx, annot, text.c_str());
                    } else if (standard.empty() && !stampName.empty() && info.text.empty()) {
                        // 自定义章面文字也要落到 /Contents，列表里才看得到
                        pdf_set_annot_contents(ctx, annot, stampName.c_str());
                    }
                }
                if (opacity >= 0.0 && opacity <= 1.0) {
                    pdf_set_annot_opacity(ctx, annot, static_cast<float>(opacity));
                }

                // ---- 重画外观 ----
                bool custom = false;
                if (info.kind == AnnotKind::FreeText) {
                    const float* bg = hasFill ? fill : nullptr;
                    custom = applyFreeTextAppearance(ctx, doc, annot, rectToUser(t, rect), text, c,
                                                     bg);
                } else if (info.kind == AnnotKind::Square || info.kind == AnnotKind::Circle) {
                    custom = applyShapeAppearance(ctx, doc, annot, info.kind, rectToUser(t, rect), c,
                                                  hasFill || clearFill, fill, border,
                                                  fz_make_point(0, 0), fz_make_point(0, 0));
                } else if (info.kind == AnnotKind::Line) {
                    // Line 没有可写的 /Rect，落位框只能按端点现算，/Rect 与 /AP 的 BBox 保持一致
                    const double lw = border > 0.0 ? border : 2.0;
                    RectD box;
                    box.x0 = std::min(la.x, lb.x) - lw;
                    box.y0 = std::min(la.y, lb.y) - lw;
                    box.x1 = std::max(la.x, lb.x) + lw;
                    box.y1 = std::max(la.y, lb.y) + lw;
                    const fz_rect ur = rectToUser(t, box);
                    custom = applyShapeAppearance(ctx, doc, annot, info.kind, ur, c, false, fill,
                                                  border, pointToUser(t, la.x, la.y),
                                                  pointToUser(t, lb.x, lb.y));
                    setLineAnnotRect(ctx, annot, ur);
                } else if (info.kind == AnnotKind::Stamp) {
                    // 图片印章：没指定新章名就保留原图（矩形变化由 /Rect ↔ /BBox 映射完成），
                    // 免去重新读盘，也不会把用户的原图换成文字章。
                    const bool imageStamp = stampImageFromAppearance(ctx, annot) != nullptr;
                    if (!imageStamp || !stampName.empty()) {
                        const std::string standard = normalizeStampName(stampName);
                        std::string display =
                            standard.empty() ? (stampName.empty() ? text : stampName)
                                             : stampDisplayText(standard);
                        custom = applyStampAppearance(ctx, doc, annot, rectToUser(t, rect), display,
                                                      c, nullptr);
                    } else {
                        custom = true;
                    }
                }
                if (!custom) pdf_update_annot(ctx, annot);
            }
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (page != nullptr) pdf_drop_page(ctx, page);
    }

    if (!failed) {
        fz_try(ctx) {
            pdf_write_options opts = writeOptions();
            savePdfDocU8(ctx, doc, output, &opts);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }
    pdf_drop_document(ctx, doc);

    if (failed) {
        return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : pw::i18n::t("修改批注失败"));
    }
    if (matched == 0) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有找到要修改的批注"));
    }
    return Status::success();
}

// 删除批注。
Status deleteAnnots(fz_context* ctx, const fs::path& input, const fs::path& output,
                    const std::vector<int>& ids, const std::string& password) {
    if (ids.empty()) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有要删除的批注"));
    }

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;

    fz_try(ctx) {
        doc = openPdfDocU8(ctx, input);
        if (doc == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("无法打开源 PDF"));
        std::string why;
        if (!authenticatePdf(ctx, doc, password, &why)) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "%s", why.c_str());
        }
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) {
        if (doc != nullptr) pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::IoError, msg);
    }

    int removed = 0;
    for (int id : ids) {
        if (failed) break;
        if (id <= 0) continue;
        pdf_page* page = nullptr;
        fz_try(ctx) {
            int pageIndex = -1;
            pdf_annot* annot = findAnnotById(ctx, doc, id, &pageIndex, &page);
            if (annot != nullptr) {
                pdf_delete_annot(ctx, page, annot);
                ++removed;
            }
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (page != nullptr) pdf_drop_page(ctx, page);
    }

    if (!failed) {
        fz_try(ctx) {
            pdf_write_options opts = writeOptions();
            savePdfDocU8(ctx, doc, output, &opts);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }
    pdf_drop_document(ctx, doc);

    if (failed) return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : pw::i18n::t("删除批注失败"));
    if (removed == 0) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有找到要删除的批注"));
    }
    return Status::success();
}

// 超链接：外链直接给 URL；文档内跳转给 "#page=N"（也认 "第3页" / "P3" / "page 3" / "3"）。
std::string normalizeLinkUri(const std::string& uri) {
    std::string s = uri;  // 只去首尾空白，URL 内部空格原样保留
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                          s.back() == '\n')) {
        s.pop_back();
    }
    if (s.empty()) return s;
    if (s[0] == '#') return s;  // 已经是 MuPDF 认的写法

    std::string compact;  // 判定页码时允许 "第 3 页" 这种带空格的写法
    for (char c : s) {
        if (c == ' ' || c == '\t') continue;
        compact.push_back(c);
    }

    auto allDigits = [](const std::string& t) {
        if (t.empty()) return false;
        for (char c : t) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        }
        return true;
    };

    // 纯数字
    if (allDigits(compact)) return "#page=" + compact;

    // "第N页" / "第N"
    const std::string kDi = "\xE7\xAC\xAC";  // 第
    const std::string kYe = "\xE9\xA1\xB5";  // 页
    if (compact.size() > kDi.size() && compact.compare(0, kDi.size(), kDi) == 0) {
        std::string rest = compact.substr(kDi.size());
        if (rest.size() >= kYe.size() &&
            rest.compare(rest.size() - kYe.size(), kYe.size(), kYe) == 0) {
            rest = rest.substr(0, rest.size() - kYe.size());
        }
        if (allDigits(rest)) return "#page=" + rest;
    }

    // "P3" / "Page3" / "P3页"
    if (compact[0] == 'p' || compact[0] == 'P') {
        std::size_t k = 1;
        if (compact.size() >= 4) {
            const std::string head = compact.substr(0, 4);
            if (head == "page" || head == "Page" || head == "PAGE") k = 4;
        }
        std::string rest = compact.substr(k);
        if (rest.size() >= kYe.size() &&
            rest.compare(rest.size() - kYe.size(), kYe.size(), kYe) == 0) {
            rest = rest.substr(0, rest.size() - kYe.size());
        }
        if (allDigits(rest)) return "#page=" + rest;
    }
    return s;
}

Status writeLink(fz_context* ctx, const fs::path& input, const fs::path& output,
                 const LinkSpec& link, const std::string& password) {
    const std::string uri = normalizeLinkUri(link.uri);
    if (uri.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("链接地址为空"));
    if (link.rect.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("链接区域为空"));

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    fz_try(ctx) {
        doc = openPdfDocU8(ctx, input);
        if (doc == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("无法打开源 PDF"));
        if (fz_needs_password(ctx, reinterpret_cast<fz_document*>(doc))) {
            if (password.empty()) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("文档已加密，需要密码"));
            if (!fz_authenticate_password(ctx, reinterpret_cast<fz_document*>(doc),
                                          password.c_str())) {
                fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("文档已加密，密码错误"));
            }
        }
        const int pageCount = pdf_count_pages(ctx, doc);
        if (link.page < 0 || link.page >= pageCount) {
            fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("页号越界"));
        }
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) {
        if (doc != nullptr) pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::InvalidArgument, msg);
    }

    pdf_page* page = nullptr;
    fz_try(ctx) {
        page = pdf_load_page(ctx, doc, link.page);
        PageTransform t = pageTransform(ctx, pdf_lookup_page_obj(ctx, doc, link.page));
        pdf_create_link(ctx, page, rectToUser(t, link.rect), uri.c_str());
        pdf_write_options opts = writeOptions();
        savePdfDocU8(ctx, doc, output, &opts);
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (page != nullptr) pdf_drop_page(ctx, page);
    pdf_drop_document(ctx, doc);

    if (failed) return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : pw::i18n::t("添加链接失败"));
    return Status::success();
}

// ---------------------------------------------------------------------------
// 表单：读 / 填 / 建
// ---------------------------------------------------------------------------

// 统一的打开（含密码校验）。失败时抛 MuPDF 异常，调用方用 fz_catch 接。
pdf_document* openPdfForEdit(fz_context* ctx, const fs::path& input, const std::string& password) {
    pdf_document* doc = openPdfDocU8(ctx, input);
    if (doc == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("无法打开源 PDF"));
    fz_document* fzdoc = reinterpret_cast<fz_document*>(doc);
    if (fz_needs_password(ctx, fzdoc)) {
        if (password.empty()) {
            fz_drop_document(ctx, fzdoc);
            fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("文档已加密，需要密码"));
        }
        if (!fz_authenticate_password(ctx, fzdoc, password.c_str())) {
            fz_drop_document(ctx, fzdoc);
            fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("文档已加密，密码错误"));
        }
    }
    return doc;
}

FieldKind fieldKindFromWidget(enum pdf_widget_type type) {
    switch (type) {
        case PDF_WIDGET_TYPE_TEXT: return FieldKind::Text;
        case PDF_WIDGET_TYPE_CHECKBOX:
        case PDF_WIDGET_TYPE_RADIOBUTTON: return FieldKind::Checkbox;
        case PDF_WIDGET_TYPE_COMBOBOX:
        case PDF_WIDGET_TYPE_LISTBOX: return FieldKind::Choice;
        case PDF_WIDGET_TYPE_SIGNATURE: return FieldKind::Signature;
        default: return FieldKind::Unknown;
    }
}

fz_rect dispRectFromUser(const PageTransform& t, fz_rect r) {
    return fz_transform_rect(r, t.ctm);
}

RectD rectFromFz(fz_rect r) {
    RectD out;
    out.x0 = r.x0;
    out.y0 = r.y0;
    out.x1 = r.x1;
    out.y1 = r.y1;
    return out;
}

// 逐页遍历 widget，把字段信息收出来
Result<std::vector<FormField>> readFormFields(fz_context* ctx, const fs::path& input,
                                              const std::string& password) {
    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    std::vector<FormField> out;

    fz_try(ctx) { doc = openPdfForEdit(ctx, input, password); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) return Status::error(ErrorCode::IoError, msg);

    const int pageCount = pdf_count_pages(ctx, doc);
    for (int i = 0; i < pageCount && !failed; ++i) {
        pdf_page* page = nullptr;
        fz_try(ctx) {
            page = pdf_load_page(ctx, doc, i);
            PageTransform t = pageTransform(ctx, pdf_lookup_page_obj(ctx, doc, i));
            pdf_annot* widget = pdf_first_widget(ctx, page);
            while (widget != nullptr) {
                pdf_obj* obj = pdf_annot_obj(ctx, widget);
                FormField f;
                f.page = i;
                f.kind = fieldKindFromWidget(pdf_widget_type(ctx, widget));

                char* name = pdf_load_field_name(ctx, obj);
                if (name != nullptr) {
                    f.name = name;
                    fz_free(ctx, name);
                }
                if (f.name.empty()) f.name = pw::i18n::t("(未命名字段)");

                const char* value = pdf_field_value(ctx, obj);
                f.value = value != nullptr ? value : "";
                f.readOnly = pdf_widget_is_readonly(ctx, widget) != 0;
                f.rect = rectFromFz(dispRectFromUser(t, pdf_bound_widget(ctx, widget)));

                if (f.kind == FieldKind::Choice) {
                    int n = pdf_choice_field_option_count(ctx, obj);
                    for (int k = 0; k < n; ++k) {
                        const char* opt = pdf_choice_field_option(ctx, obj, 0, k);
                        if (opt != nullptr) f.options.push_back(opt);
                    }
                }
                out.push_back(f);
                widget = pdf_next_widget(ctx, widget);
            }
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (page != nullptr) pdf_drop_page(ctx, page);
    }

    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, msg);
    return out;
}

// 勾选框的 "开 / 关" 文本规整
bool isOnValue(const std::string& v) {
    std::string s;
    for (char c : v) s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return s == "1" || s == "yes" || s == "on" || s == "true" || s == "checked";
}

Status writeFormFill(fz_context* ctx, const fs::path& input, const fs::path& output,
                     const std::vector<FieldValue>& values, const std::string& password) {
    if (values.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有填写任何字段"));

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    int matched = 0;

    fz_try(ctx) { doc = openPdfForEdit(ctx, input, password); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) return Status::error(ErrorCode::IoError, msg);

    const int pageCount = pdf_count_pages(ctx, doc);
    for (int i = 0; i < pageCount && !failed; ++i) {
        pdf_page* page = nullptr;
        fz_try(ctx) {
            page = pdf_load_page(ctx, doc, i);
            pdf_annot* widget = pdf_first_widget(ctx, page);
            while (widget != nullptr) {
                pdf_annot* next = pdf_next_widget(ctx, widget);
                pdf_obj* obj = pdf_annot_obj(ctx, widget);

                char* name = pdf_load_field_name(ctx, obj);
                std::string fieldName = name != nullptr ? name : "";
                if (name != nullptr) fz_free(ctx, name);

                for (const FieldValue& item : values) {
                    if (fieldName != item.name) continue;
                    const enum pdf_widget_type wt = pdf_widget_type(ctx, widget);
                    int changed = 0;
                    if (wt == PDF_WIDGET_TYPE_CHECKBOX || wt == PDF_WIDGET_TYPE_RADIOBUTTON) {
                        changed = pdf_set_annot_field_value(ctx, doc, widget,
                                                            isOnValue(item.value) ? "1" : "0", 1);
                    } else if (wt == PDF_WIDGET_TYPE_COMBOBOX || wt == PDF_WIDGET_TYPE_LISTBOX) {
                        changed = pdf_set_choice_field_value(ctx, widget, item.value.c_str());
                    } else if (wt == PDF_WIDGET_TYPE_TEXT) {
                        changed = pdf_set_text_field_value(ctx, widget, item.value.c_str());
                    } else if (wt == PDF_WIDGET_TYPE_SIGNATURE) {
                        // 签名域不在这里填
                        changed = 0;
                    } else {
                        changed = pdf_set_annot_field_value(ctx, doc, widget, item.value.c_str(), 1);
                    }
                    (void)changed;
                    pdf_update_widget(ctx, widget);
                    ++matched;
                    break;
                }
                widget = next;
            }
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (page != nullptr) pdf_drop_page(ctx, page);
    }

    if (!failed && matched == 0) {
        failed = true;
        std::snprintf(msg, sizeof(msg), pw::i18n::t("文档里没有这些字段名，一个都没填上"));
    }

    if (!failed) {
        fz_try(ctx) {
            pdf_write_options opts = writeOptions();
            savePdfDocU8(ctx, doc, output, &opts);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, msg);
    return Status::success();
}

// 一个 widget 的"空白外观"：白底 + 灰框，可选把默认值画进去（用 CJK 字体，中文才显示）
pdf_obj* makeWidgetAppearance(fz_context* ctx, pdf_document* doc, fz_rect urect, const char* fontName,
                              pdf_obj* fontRef, const std::string& text) {
    pdf_obj* form = nullptr;
    fz_buffer* buf = nullptr;
    fz_try(ctx) {
        const double w = std::max(1.0, double(urect.x1 - urect.x0));
        const double h = std::max(1.0, double(urect.y1 - urect.y0));
        buf = fz_new_buffer(ctx, 256);
        fz_append_printf(ctx, buf,
                         "q 1 1 1 rg 0 0 %.2f %.2f re f 0.5 0.5 0.5 RG 0.8 w 0.4 0.4 %.2f %.2f re S Q\n",
                         w, h, std::max(0.0, w - 0.8), std::max(0.0, h - 0.8));
        const std::string hex = utf16HexOf(text);
        if (!hex.empty()) {
            const double size = std::max(4.0, std::min(12.0, h * 0.7));
            // 字体是非嵌入 CJK（UTF16 编码），所以文字必须写成 <hex> 而不是 (literal)
            fz_append_printf(ctx, buf,
                             "q 0 0 %.2f %.2f re W n BT /%s %.2f Tf 0 g 2 %.2f Td <%s> Tj ET Q\n",
                             w, h, fontName, size, size * 0.3, hex.c_str());
        }
        form = pdf_new_dict(ctx, doc, 8);
        pdf_dict_put(ctx, form, PDF_NAME(Type), PDF_NAME(XObject));
        pdf_dict_put(ctx, form, PDF_NAME(Subtype), PDF_NAME(Form));
        pdf_obj* bbox = pdf_new_array(ctx, doc, 4);
        pdf_array_push_real(ctx, bbox, 0);
        pdf_array_push_real(ctx, bbox, 0);
        pdf_array_push_real(ctx, bbox, double(urect.x1 - urect.x0));
        pdf_array_push_real(ctx, bbox, double(urect.y1 - urect.y0));
        pdf_dict_put_drop(ctx, form, PDF_NAME(BBox), bbox);
        pdf_obj* res = pdf_new_dict(ctx, doc, 2);
        if (fontRef != nullptr) {
            pdf_obj* fonts = pdf_new_dict(ctx, doc, 1);
            pdf_dict_puts(ctx, fonts, fontName, fontRef);
            pdf_dict_put_drop(ctx, res, PDF_NAME(Font), fonts);
        }
        pdf_dict_put_drop(ctx, form, PDF_NAME(Resources), res);
        return pdf_add_stream(ctx, doc, buf, form, 0);
    }
    fz_catch(ctx) { form = nullptr; }
    if (buf != nullptr) fz_drop_buffer(ctx, buf);
    return form;
}

Status writeFormCreate(fz_context* ctx, const fs::path& input, const fs::path& output,
                       const std::vector<FieldSpec>& fields, const std::string& password) {
    if (fields.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有要创建的字段"));

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    fz_font* font = nullptr;
    pdf_obj* fontRef = nullptr;
    int created = 0;

    fz_try(ctx) {
        doc = openPdfForEdit(ctx, input, password);
        // 字段的 /DA 要能写中文，但嵌入字体动辄 20MB：用 MuPDF 的非嵌入 UTF16 CJK 字体。
        fz_try(ctx) { font = fz_new_cjk_font(ctx, FZ_ADOBE_GB); }
        fz_catch(ctx) { font = nullptr; }
        if (font != nullptr) {
            fz_try(ctx) { fontRef = pdf_add_cjk_font(ctx, doc, font, FZ_ADOBE_GB, 0, 0); }
            fz_catch(ctx) { fontRef = nullptr; }
        }

        pdf_obj* root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
        pdf_obj* acro = pdf_dict_get(ctx, root, PDF_NAME(AcroForm));
        if (!pdf_is_dict(ctx, acro)) {
            acro = pdf_new_dict(ctx, doc, 6);
            pdf_dict_put_drop(ctx, root, PDF_NAME(AcroForm), acro);
            acro = pdf_dict_get(ctx, root, PDF_NAME(AcroForm));
        }
        pdf_obj* acroFields = pdf_dict_get(ctx, acro, PDF_NAME(Fields));
        if (!pdf_is_array(ctx, acroFields)) {
            acroFields = pdf_new_array(ctx, doc, 4);
            pdf_dict_put_drop(ctx, acro, PDF_NAME(Fields), acroFields);
            acroFields = pdf_dict_get(ctx, acro, PDF_NAME(Fields));
        }
        const char* daName = "PwForm";
        pdf_obj* dr = pdf_dict_get(ctx, acro, PDF_NAME(DR));
        if (!pdf_is_dict(ctx, dr)) {
            dr = pdf_new_dict(ctx, doc, 4);
            pdf_dict_put_drop(ctx, acro, PDF_NAME(DR), dr);
            dr = pdf_dict_get(ctx, acro, PDF_NAME(DR));
        }
        pdf_obj* drFonts = pdf_dict_get(ctx, dr, PDF_NAME(Font));
        if (!pdf_is_dict(ctx, drFonts)) {
            drFonts = pdf_new_dict(ctx, doc, 4);
            pdf_dict_put_drop(ctx, dr, PDF_NAME(Font), drFonts);
            drFonts = pdf_dict_get(ctx, dr, PDF_NAME(Font));
        }
        if (fontRef != nullptr) pdf_dict_puts(ctx, drFonts, daName, fontRef);
        char da[64];
        std::snprintf(da, sizeof(da), "/%s 10 Tf 0 g", daName);
        pdf_dict_put_text_string(ctx, acro, PDF_NAME(DA), da);
        pdf_dict_put_int(ctx, acro, PDF_NAME(SigFlags), 3);

        const int pageCount = pdf_count_pages(ctx, doc);
        for (const FieldSpec& spec : fields) {
            if (spec.page < 0 || spec.page >= pageCount) {
                fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("新建字段的页号越界"));
            }
            if (spec.rect.empty()) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("新建字段的区域为空"));
            if (spec.name.empty()) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("字段名不能为空"));

            pdf_obj* pageobj = pdf_lookup_page_obj(ctx, doc, spec.page);
            PageTransform t = pageTransform(ctx, pageobj);
            fz_rect urect = rectToUser(t, spec.rect);

            pdf_obj* w = pdf_new_dict(ctx, doc, 14);
            pdf_dict_put(ctx, w, PDF_NAME(Type), PDF_NAME(Annot));
            pdf_dict_put(ctx, w, PDF_NAME(Subtype), PDF_NAME(Widget));
            switch (spec.kind) {
                case FieldKind::Checkbox:
                    pdf_dict_put(ctx, w, PDF_NAME(FT), PDF_NAME(Btn));
                    {
                        pdf_obj* offName = pdf_new_name(ctx, "Off");
                        pdf_dict_put(ctx, w, PDF_NAME(V), offName);
                        pdf_drop_obj(ctx, offName);
                    }
                    break;
                case FieldKind::Choice: {
                    pdf_dict_put(ctx, w, PDF_NAME(FT), PDF_NAME(Ch));
                    pdf_obj* opt = pdf_new_array(ctx, doc, static_cast<int>(
                        spec.options.size() > 1 ? spec.options.size() : 1));
                    if (!spec.options.empty()) {
                        for (const std::string& o : spec.options) {
                            pdf_array_push_text_string(ctx, opt, o.c_str());
                        }
                        pdf_dict_put_text_string(ctx, w, PDF_NAME(V),
                                                 spec.options.front().c_str());
                    }
                    pdf_dict_put_drop(ctx, w, PDF_NAME(Opt), opt);
                } break;
                case FieldKind::Signature:
                    pdf_dict_put(ctx, w, PDF_NAME(FT), PDF_NAME(Sig));
                    break;
                default:
                    pdf_dict_put(ctx, w, PDF_NAME(FT), PDF_NAME(Tx));
                    break;
            }
            pdf_dict_put_text_string(ctx, w, PDF_NAME(T), spec.name.c_str());
            pdf_dict_put_int(ctx, w, PDF_NAME(F), 4);  // Print
            pdf_dict_put_text_string(ctx, w, PDF_NAME(DA), da);

            pdf_obj* rectArr = pdf_new_array(ctx, doc, 4);
            pdf_array_push_real(ctx, rectArr, double(urect.x0));
            pdf_array_push_real(ctx, rectArr, double(urect.y0));
            pdf_array_push_real(ctx, rectArr, double(urect.x1));
            pdf_array_push_real(ctx, rectArr, double(urect.y1));
            pdf_dict_put_drop(ctx, w, PDF_NAME(Rect), rectArr);
            pdf_dict_put(ctx, w, PDF_NAME(P), pageobj);

            // 外观：勾选框给两态，其余给一张白底框
            pdf_obj* ap = pdf_new_dict(ctx, doc, 2);
            if (spec.kind == FieldKind::Checkbox) {
                pdf_obj* states = pdf_new_dict(ctx, doc, 2);
                pdf_obj* on = makeWidgetAppearance(ctx, doc, urect, daName, fontRef, "X");
                pdf_obj* off = makeWidgetAppearance(ctx, doc, urect, daName, fontRef, "");
                if (off != nullptr) pdf_dict_put_drop(ctx, states, PDF_NAME(Off), off);
                if (on != nullptr) pdf_dict_put_drop(ctx, states, PDF_NAME(Yes), on);
                pdf_dict_put_drop(ctx, ap, PDF_NAME(N), states);
                pdf_obj* as = pdf_new_name(ctx, "Off");
                pdf_dict_put(ctx, w, PDF_NAME(AS), as);
                pdf_drop_obj(ctx, as);
                pdf_obj* v = pdf_new_name(ctx, "Off");
                pdf_dict_put(ctx, w, PDF_NAME(V), v);
                pdf_drop_obj(ctx, v);
            } else {
                pdf_obj* on = makeWidgetAppearance(ctx, doc, urect, daName, fontRef,
                                                   spec.kind == FieldKind::Choice && !spec.options.empty()
                                                       ? spec.options.front()
                                                       : std::string());
                if (on != nullptr) pdf_dict_put_drop(ctx, ap, PDF_NAME(N), on);
            }
            pdf_dict_put_drop(ctx, w, PDF_NAME(AP), ap);

            pdf_obj* wref = pdf_add_object_drop(ctx, doc, w);

            pdf_obj* annots = pdf_dict_get(ctx, pageobj, PDF_NAME(Annots));
            if (!pdf_is_array(ctx, annots)) {
                annots = pdf_new_array(ctx, doc, 2);
                pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Annots), annots);
                annots = pdf_dict_get(ctx, pageobj, PDF_NAME(Annots));
            }
            pdf_array_push(ctx, annots, wref);
            pdf_array_push(ctx, acroFields, wref);
            ++created;
        }

        // 让 MuPDF 逐页重建 widget，把刚建的字段认进来
        for (int i = 0; i < pageCount; ++i) {
            pdf_page* page = nullptr;
            fz_try(ctx) {
                page = pdf_load_page(ctx, doc, i);
                pdf_annot* widget = pdf_first_widget(ctx, page);
                while (widget != nullptr) {
                    pdf_update_widget(ctx, widget);
                    widget = pdf_next_widget(ctx, widget);
                }
            }
            fz_catch(ctx) { /* 重建外观失败不致命 */ }
            if (page != nullptr) pdf_drop_page(ctx, page);
        }

        pdf_write_options opts = writeOptions();
        savePdfDocU8(ctx, doc, output, &opts);
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }

    if (fontRef != nullptr) pdf_drop_obj(ctx, fontRef);
    if (font != nullptr) fz_drop_font(ctx, font);
    if (doc != nullptr) pdf_drop_document(ctx, doc);

    if (failed) return Status::error(ErrorCode::IoError, msg);
    if (created == 0) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有创建任何字段"));
    return Status::success();
}

// ---------------------------------------------------------------------------
// 文本查找：把每页的字符按行拼成一串，再用码点序列匹配，命中框取并集
// -------------------------------------------------------------------

struct SearchCell {
    std::uint32_t cp = 0;
    fz_rect rect = fz_empty_rect;
};

std::uint32_t foldAscii(std::uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + ('a' - 'A');
    return cp;
}

std::vector<TextHit> searchTextInDoc(fz_context* ctx, pdf_document* doc, const std::string& needle,
                                     int onlyPage, bool caseSensitive) {
    std::vector<TextHit> hits;
    if (needle.empty()) return hits;

    std::vector<std::uint32_t> need = utf8Codepoints(needle);
    if (!caseSensitive) {
        for (std::uint32_t& cp : need) cp = foldAscii(cp);
    }
    if (need.empty()) return hits;

    const int pageCount = pdf_count_pages(ctx, doc);
    const int first = onlyPage >= 0 ? onlyPage : 0;
    const int last = onlyPage >= 0 ? std::min(onlyPage, pageCount - 1) : pageCount - 1;

    for (int i = first; i <= last; ++i) {
        fz_page* pg = nullptr;
        fz_stext_page* stext = nullptr;
        fz_try(ctx) {
            pg = fz_load_page(ctx, reinterpret_cast<fz_document*>(doc), i);
            stext = fz_new_stext_page_from_page(ctx, pg, nullptr);
        }
        fz_catch(ctx) { stext = nullptr; }
        if (pg != nullptr) fz_drop_page(ctx, pg);
        if (stext == nullptr) continue;

        PageTransform t = pageTransform(ctx, pdf_lookup_page_obj(ctx, doc, i));
        std::vector<SearchCell> cells;

        fz_try(ctx) {
            for (fz_stext_block* block = stext->first_block; block != nullptr; block = block->next) {
                if (block->type != FZ_STEXT_BLOCK_TEXT) continue;
                for (fz_stext_line* line = block->u.t.first_line; line != nullptr; line = line->next) {
                    // 行与行之间插一个换行，避免跨行误命中
                    if (!cells.empty()) {
                        SearchCell nl;
                        nl.cp = '\n';
                        nl.rect = fz_empty_rect;
                        cells.push_back(nl);
                    }
                    fz_rect prev = fz_empty_rect;
                    for (fz_stext_char* ch = line->first_char; ch != nullptr; ch = ch->next) {
                        if (ch->c <= 0) continue;
                        // 注意：stext 的坐标已经是"显示空间"（fz_run_page_contents 用的 page ctm
                        // 已把 y 翻过来），这里不能再乘 t.ctm，否则会二次翻转、位置跑到对侧。
                        fz_rect dr = fz_rect_from_quad(ch->quad);
                        if (!fz_is_empty_rect(prev)) {
                            const double gap = double(dr.x0) - double(prev.x1);
                            if (gap > double(ch->size) * 0.28 && gap < double(ch->size) * 3.0) {
                                SearchCell sp;
                                sp.cp = ' ';
                                sp.rect = fz_make_rect(prev.x1, dr.y0, dr.x0, dr.y1);
                                cells.push_back(sp);
                            }
                        }
                        SearchCell c;
                        c.cp = caseSensitive
                                   ? static_cast<std::uint32_t>(ch->c)
                                   : foldAscii(static_cast<std::uint32_t>(ch->c));
                        c.rect = dr;
                        cells.push_back(c);
                        prev = dr;
                    }
                }
            }
        }
        fz_catch(ctx) {
            fz_drop_stext_page(ctx, stext);
            continue;
        }
        fz_drop_stext_page(ctx, stext);

        if (cells.empty() || cells.size() < need.size()) continue;
        for (std::size_t at = 0; at + need.size() <= cells.size(); ++at) {
            bool match = true;
            for (std::size_t k = 0; k < need.size(); ++k) {
                if (cells[at + k].cp != need[k]) {
                    match = false;
                    break;
                }
            }
            if (!match) continue;
            fz_rect box = fz_empty_rect;
            std::string matched;
            for (std::size_t k = 0; k < need.size(); ++k) {
                const fz_rect& r = cells[at + k].rect;
                if (!fz_is_empty_rect(r)) box = fz_is_empty_rect(box) ? r : fz_union_rect(box, r);
                appendUtf8(&matched, static_cast<int>(cells[at + k].cp));
            }
            if (fz_is_empty_rect(box)) continue;
            TextHit hit;
            hit.page = i;
            hit.rect = rectFromFz(box);
            hit.text = matched;
            hits.push_back(hit);
            at += need.size() - 1;
        }
    }
    return hits;
}

Result<std::vector<TextHit>> readFindText(fz_context* ctx, const fs::path& input,
                                          const std::string& needle, int page,
                                          const std::string& password) {
    if (needle.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("查找内容为空"));

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    fz_try(ctx) { doc = openPdfForEdit(ctx, input, password); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) return Status::error(ErrorCode::IoError, msg);

    std::vector<TextHit> hits;
    fz_try(ctx) { hits = searchTextInDoc(ctx, doc, needle, page, false); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, msg);
    return hits;
}

// ---------------------------------------------------------------------------
// 取"字符中心落在矩形里"的文字：预览框一段文字，用它把原文带出来
// -------------------------------------------------------------------

std::string textInRectOfDoc(fz_context* ctx, pdf_document* doc, int pageIndex, const RectD& rect) {
    std::string text;
    const int pageCount = pdf_count_pages(ctx, doc);
    if (pageIndex < 0 || pageIndex >= pageCount) return text;

    fz_page* pg = nullptr;
    fz_stext_page* stext = nullptr;
    fz_try(ctx) {
        pg = fz_load_page(ctx, reinterpret_cast<fz_document*>(doc), pageIndex);
        stext = fz_new_stext_page_from_page(ctx, pg, nullptr);
    }
    fz_catch(ctx) { stext = nullptr; }
    if (pg != nullptr) fz_drop_page(ctx, pg);
    if (stext == nullptr) return text;

    fz_try(ctx) {
        for (fz_stext_block* block = stext->first_block; block != nullptr; block = block->next) {
            if (block->type != FZ_STEXT_BLOCK_TEXT) continue;
            for (fz_stext_line* line = block->u.t.first_line; line != nullptr; line = line->next) {
                std::string lineText;
                fz_rect prev = fz_empty_rect;
                for (fz_stext_char* ch = line->first_char; ch != nullptr; ch = ch->next) {
                    if (ch->c <= 0) continue;
                    // stext 的 quad 已经是显示空间（和 searchTextInDoc 同理，不能再乘 ctm）
                    const fz_rect dr = fz_rect_from_quad(ch->quad);
                    const double cx = (double(dr.x0) + double(dr.x1)) * 0.5;
                    const double cy = (double(dr.y0) + double(dr.y1)) * 0.5;
                    if (cx < rect.x0 || cx > rect.x1 || cy < rect.y0 || cy > rect.y1) continue;
                    if (!fz_is_empty_rect(prev)) {
                        const double gap = double(dr.x0) - double(prev.x1);
                        if (gap > double(ch->size) * 0.28) lineText.push_back(' ');
                    }
                    appendUtf8(&lineText, ch->c);
                    prev = dr;
                }
                if (lineText.empty()) continue;  // 只有部分文字落进框，空行不往结果里塞
                if (!text.empty()) text.push_back('\n');
                text += lineText;
            }
        }
    }
    fz_catch(ctx) {
        fz_drop_stext_page(ctx, stext);
        return std::string();
    }
    fz_drop_stext_page(ctx, stext);
    return text;
}

Result<std::string> readTextInRect(fz_context* ctx, const fs::path& input, int page,
                                   const RectD& rect, const std::string& password) {
    if (rect.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("矩形太小"));

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    fz_try(ctx) { doc = openPdfForEdit(ctx, input, password); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) return Status::error(ErrorCode::IoError, msg);

    std::string text;
    fz_try(ctx) { text = textInRectOfDoc(ctx, doc, page, rect); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, msg);
    return text;
}

// ---------------------------------------------------------------------------
// 在已有文档某页追加一层“看得见的文字”（显示空间坐标，复用 OCR 的 Form XObject 套路）
// -------------------------------------------------------------------

struct TextPlacement {
    RectD rect;
    std::string text;
    double fontSize = 0.0;   // 0 用矩形高度
    std::string colorHex;    // 空 = 黑
    bool bold = false;
    bool italic = false;
};

// 写文字时的 run 拆分：可打印 ASCII / Latin-1 走 base14 Helvetica（字宽真实，
// 不会像非嵌入 CJK 字体那样每个字母都占满一个全角），汉字与全角标点走 CJK 字体。
struct TextRun {
    bool latin = true;
    std::vector<std::uint32_t> cps;
    std::string hex;
};

std::vector<TextRun> splitTextRuns(const std::string& text) {
    std::vector<TextRun> runs;
    for (std::uint32_t cp : utf8Codepoints(text)) {
        const bool latin = (cp >= 0x20 && cp <= 0xFF && cp != 0x7F);
        if (runs.empty() || runs.back().latin != latin) {
            TextRun r;
            r.latin = latin;
            runs.push_back(r);
        }
        TextRun& r = runs.back();
        r.cps.push_back(cp);
        char code[16];
        if (latin) {
            std::snprintf(code, sizeof(code), "%02X", static_cast<unsigned>(cp));
            r.hex += code;
        } else {
            // CJK 字体走 unicode 编码（UniGB-UCS2-H），写 UTF-16BE 码值
            if (cp >= 0x10000) {
                const std::uint32_t v = cp - 0x10000;
                std::snprintf(code, sizeof(code), "%04X%04X",
                              static_cast<unsigned>(0xD800 + (v >> 10)),
                              static_cast<unsigned>(0xDC00 + (v & 0x3FF)));
            } else {
                std::snprintf(code, sizeof(code), "%04X", static_cast<unsigned>(cp));
            }
            r.hex += code;
        }
    }
    return runs;
}

double runWidth(fz_context* ctx, fz_font* helv, const TextRun& r, double size) {
    if (!r.latin) return double(r.cps.size()) * size;  // CJK 字体：一个字一个 em
    if (helv == nullptr) return double(r.cps.size()) * size * 0.5;
    double w = 0.0;
    for (std::uint32_t cp : r.cps) {
        int gid = 0;
        fz_try(ctx) { gid = fz_encode_character(ctx, helv, int(cp)); }
        fz_catch(ctx) { gid = 0; }
        double adv = 0.5;
        if (gid > 0) {
            fz_try(ctx) { adv = double(fz_advance_glyph(ctx, helv, gid, 0)); }
            fz_catch(ctx) { adv = 0.5; }
        }
        w += adv * size;
    }
    return w;
}

int writeTextLayer(fz_context* ctx, pdf_document* doc, int pageIndex,
                   const std::vector<TextPlacement>& items, fz_font*& font, pdf_obj*& fontRef,
                   bool backdrop) {
    if (items.empty()) return 0;
    if (font == nullptr || fontRef == nullptr) {
        fz_try(ctx) {
            font = fz_new_cjk_font(ctx, FZ_ADOBE_GB);
            fontRef = pdf_add_cjk_font(ctx, doc, font, FZ_ADOBE_GB, 0, 0);
        }
        fz_catch(ctx) { fontRef = nullptr; }
    }
    if (font == nullptr || fontRef == nullptr) return -1;

    pdf_obj* pageobj = pdf_lookup_page_obj(ctx, doc, pageIndex);
    PageTransform t = pageTransform(ctx, pageobj);
    const double dispW = double(t.dispbox.x1 - t.dispbox.x0);
    const double dispH = double(t.dispbox.y1 - t.dispbox.y0);

    // base14 Helvetica 四个字重/字形：拉丁字母用真实字宽和真字重，
    // 不用 CJK 字体的全角推进（加粗也不会把字母撑成方块）
    static const char* const kLatinBase[4] = {"Helvetica", "Helvetica-Bold", "Helvetica-Oblique",
                                             "Helvetica-BoldOblique"};
    static const char* const kLatinRes[4] = {"Helv", "HelvB", "HelvI", "HelvBI"};
    fz_font* latin[4] = {nullptr, nullptr, nullptr, nullptr};
    pdf_obj* latinRef[4] = {nullptr, nullptr, nullptr, nullptr};
    for (int k = 0; k < 4; ++k) {
        fz_try(ctx) {
            latin[k] = fz_new_base14_font(ctx, kLatinBase[k]);
            latinRef[k] = pdf_add_simple_font(ctx, doc, latin[k], PDF_SIMPLE_ENCODING_LATIN);
        }
        fz_catch(ctx) {
            pdf_drop_obj(ctx, latinRef[k]);
            latinRef[k] = nullptr;
        }
    }

    int written = 0;
    fz_buffer* buf = nullptr;
    pdf_obj* res = nullptr;
    fz_try(ctx) {
        res = pdf_new_dict(ctx, doc, 2);
        pdf_obj* fonts = pdf_new_dict(ctx, doc, 5);
        pdf_dict_puts(ctx, fonts, "PwText", fontRef);
        for (int k = 0; k < 4; ++k) {
            if (latinRef[k] != nullptr) pdf_dict_puts(ctx, fonts, kLatinRes[k], latinRef[k]);
        }
        pdf_dict_put_drop(ctx, res, PDF_NAME(Font), fonts);
        for (int k = 0; k < 4; ++k) {
            if (latinRef[k] != nullptr) {
                pdf_drop_obj(ctx, latinRef[k]);
                latinRef[k] = nullptr;
            }
        }

        buf = fz_new_buffer(ctx, 4096);

        // 第一遍只铺白底：把所有要盖掉的旧内容先盖完，第二遍才写字。
        // 一行一行"盖一块写一块"在行距紧的排版上会出问题——后一行的白底会压住
        // 前一行文字探出框的半个字头（改字体时字重变粗、字高算得稍大就会露出来）。
        if (backdrop) {
            for (const TextPlacement& it : items) {
                if (it.rect.empty()) continue;
                // 盖的是"这一行的字墨"，不是整个命中框：命中框往往有 1.4 倍行高，
                // 相邻两行的框会叠在一起，按框铺白底会把上一行/下一行的字切掉半截。
                // 以这一行的基线（框底往上 0.25 字高）为参照，上下各留一点点余量。
                const double size0 =
                    it.fontSize > 0 ? it.fontSize : (it.rect.y1 - it.rect.y0) * 0.82;
                double top = it.rect.y1 - size0 * 1.06;
                double bottom = it.rect.y1 + size0 * 0.30;
                if (top < it.rect.y0 - 0.4) top = it.rect.y0 - 0.4;
                if (bottom > it.rect.y1 + 1.2) bottom = it.rect.y1 + 1.2;
                if (bottom - top < 1.0) top = bottom - 1.0;
                // 注意 y 方向：显示空间 y 向下、用户空间 y 向上，所以下扩 = 起点减、高度加。
                fz_append_printf(ctx, buf, "q 1 1 1 rg %.2f %.2f %.2f %.2f re f Q\n",
                                 it.rect.x0 - 1.0, dispH - bottom,
                                 (it.rect.x1 - it.rect.x0) + 2.0, bottom - top);
            }
        }

        for (const TextPlacement& it : items) {
            if (it.rect.empty()) continue;
            if (it.text.empty()) {
                ++written;  // 只删不写（"删掉这里的文字"）：白底已经铺过了
                continue;
            }

            double size = it.fontSize > 0 ? it.fontSize : (it.rect.y1 - it.rect.y0) * 0.82;
            if (size < 1.0) size = 1.0;

            const std::vector<TextRun> runs = splitTextRuns(it.text);
            if (runs.empty()) continue;

            // 粗体 / 斜体：拉丁走真字重（Helvetica-Bold / -Oblique / -BoldOblique），
            // 汉字没法嵌真粗体，走"错开半个点描两遍"的仿粗 + 文本矩阵错切
            const int style = (it.bold ? 1 : 0) + (it.italic ? 2 : 0);
            fz_font* latinFont = latin[style] != nullptr ? latin[style] : latin[0];
            const char* latinName = latin[style] != nullptr ? kLatinRes[style] : "PwText";
            const double shear = it.italic ? 0.21 : 0.0;  // tan(≈12°)，和常见字体的斜体角度接近

            // 新文字比原框长时缩字号，而不是把字横向压扁（压扁会糊成一条线）
            const double boxW = it.rect.x1 - it.rect.x0;
            auto widthOf = [&](double sz) {
                double w = 0.0;
                for (const TextRun& r : runs) w += runWidth(ctx, latinFont, r, sz);
                return w;
            };
            if (boxW > 1.0) {
                const double natural = widthOf(size);
                if (natural > boxW && natural > 0.1) {
                    size = size * boxW / natural * 0.98;
                    if (size < 4.0) size = 4.0;
                }
            }
            float color[3] = {0.0f, 0.0f, 0.0f};
            if (!it.colorHex.empty()) parseColorHex(it.colorHex, color);
            const double baseline = dispH - (it.rect.y1 - size * 0.25);

            double x = it.rect.x0;
            for (const TextRun& r : runs) {
                const bool useLatin = r.latin && latinFont != nullptr;
                fz_append_printf(ctx, buf,
                                 "BT /%s %.3f Tf %.3f %.3f %.3f rg 100 Tz 1 0 %.3f 1 %.2f %.2f Tm<%s> Tj ET\n",
                                 useLatin ? latinName : "PwText", size, color[0], color[1], color[2],
                                 shear, x, baseline, r.hex.c_str());
                // 汉字的仿粗：同一串再描一遍，往右错开 size 的 3.5%（约半个点），
                // 视觉上多出半根竖笔；拉丁已经是真字重，不再叠加
                if (it.bold && !useLatin) {
                    fz_append_printf(ctx, buf,
                                     "BT /PwText %.3f Tf %.3f %.3f %.3f rg 100 Tz 1 0 %.3f 1 %.2f %.2f Tm<%s> Tj ET\n",
                                     size, color[0], color[1], color[2], shear, x + size * 0.035,
                                     baseline, r.hex.c_str());
                }
                x += runWidth(ctx, latinFont, r, size);
            }
            ++written;
        }
        if (written == 0) fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("没有可写入的文字"));

        pdf_obj* form = pdf_new_dict(ctx, doc, 8);
        pdf_dict_put(ctx, form, PDF_NAME(Type), PDF_NAME(XObject));
        pdf_dict_put(ctx, form, PDF_NAME(Subtype), PDF_NAME(Form));
        pdf_obj* bbox = pdf_new_array(ctx, doc, 4);
        pdf_array_push_real(ctx, bbox, 0);
        pdf_array_push_real(ctx, bbox, 0);
        pdf_array_push_real(ctx, bbox, dispW);
        pdf_array_push_real(ctx, bbox, dispH);
        pdf_dict_put_drop(ctx, form, PDF_NAME(BBox), bbox);
        pdf_dict_put(ctx, form, PDF_NAME(Resources), res);

        fz_matrix flip = fz_make_matrix(1, 0, 0, -1, 0, float(dispH));
        fz_matrix matrix = fz_concat(t.inv, flip);
        pdf_obj* mtx = pdf_new_array(ctx, doc, 6);
        pdf_array_push_real(ctx, mtx, matrix.a);
        pdf_array_push_real(ctx, mtx, matrix.b);
        pdf_array_push_real(ctx, mtx, matrix.c);
        pdf_array_push_real(ctx, mtx, matrix.d);
        pdf_array_push_real(ctx, mtx, matrix.e);
        pdf_array_push_real(ctx, mtx, matrix.f);
        pdf_dict_put_drop(ctx, form, PDF_NAME(Matrix), mtx);

        pdf_obj* xobj = pdf_add_stream(ctx, doc, buf, form, 1);
        pdf_drop_obj(ctx, form);

        pdf_obj* pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
        if (!pdf_is_dict(ctx, pres)) {
            pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Resources), pdf_new_dict(ctx, doc, 2));
            pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
        }
        pdf_obj* pxo = pdf_dict_gets(ctx, pres, "XObject");
        if (!pdf_is_dict(ctx, pxo)) {
            pdf_dict_put_drop(ctx, pres, PDF_NAME(XObject), pdf_new_dict(ctx, doc, 2));
            pxo = pdf_dict_gets(ctx, pres, "XObject");
        }
        char name[32] = "PwEditText";
        int suffix = 0;
        while (pdf_dict_gets(ctx, pxo, name) != nullptr) {
            std::snprintf(name, sizeof(name), "PwEditText%d", ++suffix);
        }
        pdf_dict_puts(ctx, pxo, name, xobj);
        pdf_drop_obj(ctx, xobj);

        std::string post = "Q\nq /" + std::string(name) + " Do Q\n";
        pdf_obj* preStream = addOpsStream(ctx, doc, "q\n");
        pdf_obj* layerStream = addOpsStream(ctx, doc, post);
        pdf_obj* contents = pdf_dict_get(ctx, pageobj, PDF_NAME(Contents));
        if (pdf_is_array(ctx, contents)) {
            pdf_array_insert_drop(ctx, contents, preStream, 0);
            pdf_array_push_drop(ctx, contents, layerStream);
        } else {
            pdf_obj* arr = pdf_new_array(ctx, doc, 3);
            pdf_array_push_drop(ctx, arr, preStream);
            if (contents != nullptr) pdf_array_push(ctx, arr, contents);
            pdf_array_push_drop(ctx, arr, layerStream);
            pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Contents), arr);
        }
    }
    fz_catch(ctx) { written = -1; }

    if (buf != nullptr) fz_drop_buffer(ctx, buf);
    if (res != nullptr) pdf_drop_obj(ctx, res);
    for (int k = 0; k < 4; ++k) {
        if (latinRef[k] != nullptr) pdf_drop_obj(ctx, latinRef[k]);
        if (latin[k] != nullptr) fz_drop_font(ctx, latin[k]);
    }
    return written;
}

// ---------------------------------------------------------------------------
// 查找替换：命中处 redaction 真删原文字，再在原框里写新文字
// -------------------------------------------------------------------

Status writeReplaceText(fz_context* ctx, const fs::path& input, const fs::path& output,
                        const std::string& find, const std::string& replace,
                        const ReplaceOptions& opts, const std::string& password) {
    if (find.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("查找内容为空"));
    if (!opts.deleteOnly && replace.empty()) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("替换内容为空（若只想删除，请勾选“只删不写”）"));
    }

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    fz_font* font = nullptr;
    pdf_obj* fontRef = nullptr;

    fz_try(ctx) { doc = openPdfForEdit(ctx, input, password); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) return Status::error(ErrorCode::IoError, msg);

    std::vector<TextHit> hits;
    fz_try(ctx) { hits = searchTextInDoc(ctx, doc, find, -1, opts.caseSensitive); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) {
        pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::IoError, msg);
    }
    if (hits.empty()) {
        pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有找到要替换的文字"));
    }
    if (opts.limit > 0 && static_cast<int>(hits.size()) > opts.limit) {
        hits.resize(static_cast<std::size_t>(opts.limit));
    }

    // 逐页：白底覆盖原文字（deleteOnly 就到此为止）→ 需要时再压上新文字
    const int pageCount = pdf_count_pages(ctx, doc);
    for (int i = 0; i < pageCount && !failed; ++i) {
        std::vector<TextHit> pageHits;
        for (const TextHit& h : hits) {
            if (h.page == i) pageHits.push_back(h);
        }
        if (pageHits.empty()) continue;

        std::vector<TextPlacement> items;
        for (const TextHit& h : pageHits) {
            TextPlacement p;
            p.rect = h.rect;
            p.text = opts.deleteOnly ? std::string() : replace;
            p.fontSize = opts.fontSize;
            p.colorHex = opts.colorHex;
            // 新文字比原框短时右边界收一点，避免被横向拉伸
            if (!opts.deleteOnly) {
                const double size = p.fontSize > 0 ? p.fontSize : (h.rect.y1 - h.rect.y0);
                const double want = estTextWidth(replace, size);
                if (want > 1.0 && want < h.rect.width()) p.rect.x1 = p.rect.x0 + want;
            }
            items.push_back(p);
        }
        fz_try(ctx) {
            if (writeTextLayer(ctx, doc, i, items, font, fontRef, true) < 0) {
                fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("写回新文字失败"));
            }
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    if (!failed) {
        fz_try(ctx) {
            // 同上：写回的新文字用的是非嵌入 CJK 字体，不做子集化（否则体积暴涨）
            pdf_write_options wo = writeOptions();
            savePdfDocU8(ctx, doc, output, &wo);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    if (fontRef != nullptr) pdf_drop_obj(ctx, fontRef);
    if (font != nullptr) fz_drop_font(ctx, font);
    pdf_drop_document(ctx, doc);

    if (failed) return Status::error(ErrorCode::IoError, msg);
    return Status::success();
}

// ---------------------------------------------------------------------------
// 按矩形写字：预览里"框住这块 → 改字 / 加字"走这一条
// -------------------------------------------------------------------
//
// 为什么不复用 replaceText：那条路是"按文本全篇查找替换"——
//   * 框里的文字在文档里出现多次时，会把别处的同名文字一起改掉；
//   * textInRect 取出来的文本经常带换行/断词，拿去 searchTextInDoc 未必命中，
//     表现就是"框住了、点了确定、什么也没变"。
// 这里只认矩形：白底盖掉这一块（deleteOnly 就到此为止），再按框宽写新字。
// backdrop=false 时不铺白底，用于"加文字"——原内容一个字都不动。

Status writeTextAtRect(fz_context* ctx, const fs::path& input, const fs::path& output, int pageIndex,
                       const RectD& rect, const std::string& text, const ReplaceOptions& opts,
                       bool backdrop, const std::string& password) {
    if (rect.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("矩形为空"));
    if (!opts.deleteOnly && text.empty()) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("新文字为空（只想删就把 deleteOnly 打开）"));
    }

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    fz_font* font = nullptr;
    pdf_obj* fontRef = nullptr;

    fz_try(ctx) { doc = openPdfForEdit(ctx, input, password); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) return Status::error(ErrorCode::IoError, msg);

    const int pageCount = pdf_count_pages(ctx, doc);
    if (pageIndex < 0 || pageIndex >= pageCount) {
        pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::InvalidArgument,
                             std::string(pw::i18n::t("页码超出范围（这里要 0 基，文档共 ")) + std::to_string(pageCount) +
                                 pw::i18n::t(" 页）"));
    }

    TextPlacement p;
    p.rect = rect;
    p.text = opts.deleteOnly ? std::string() : text;
    p.fontSize = opts.fontSize;
    p.colorHex = opts.colorHex;
    p.bold = opts.bold;
    p.italic = opts.italic;
    // 新文字比原框短时右边界收一点，避免被横向拉伸（与 writeReplaceText 同一套算法）
    if (!opts.deleteOnly) {
        const double size = p.fontSize > 0 ? p.fontSize : (rect.y1 - rect.y0);
        const double want = estTextWidth(text, size);
        if (want > 1.0 && want < rect.width()) p.rect.x1 = p.rect.x0 + want;
    }

    std::vector<TextPlacement> items{p};
    fz_try(ctx) {
        if (writeTextLayer(ctx, doc, pageIndex, items, font, fontRef, backdrop) < 0) {
            fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("写字失败（字体或页面资源没准备好）"));
        }
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }

    if (!failed) {
        fz_try(ctx) {
            pdf_write_options wo = writeOptions();
            savePdfDocU8(ctx, doc, output, &wo);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    if (fontRef != nullptr) pdf_drop_obj(ctx, fontRef);
    if (font != nullptr) fz_drop_font(ctx, font);
    pdf_drop_document(ctx, doc);

    if (failed) return Status::error(ErrorCode::IoError, msg);
    return Status::success();
}

// ---------------------------------------------------------------------------
// 替换图片：redaction 抹掉矩形内的图像，再把新图按矩形等比铺进去
// -------------------------------------------------------------------

Status writeReplaceImage(fz_context* ctx, const fs::path& input, const fs::path& output, int pageIndex,
                         const RectD& rect, const fs::path& imagePath, const std::string& password) {
    if (rect.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("替换区域为空"));
    if (imagePath.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有指定图片"));

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    fz_image* image = nullptr;

    fz_try(ctx) {
        doc = openPdfForEdit(ctx, input, password);
        const int pageCount = pdf_count_pages(ctx, doc);
        if (pageIndex < 0 || pageIndex >= pageCount) {
            fz_throw(ctx, FZ_ERROR_GENERIC, pw::i18n::t("页号越界"));
        }
        image = loadImageU8(ctx, imagePath);
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) {
        if (image != nullptr) fz_drop_image(ctx, image);
        if (doc != nullptr) pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::InvalidArgument, msg);
    }

    // 用一块白底盖住原图，再在上面铺新图（MuPDF 的 redact 在部分文档上不可靠）
    // 铺新图（等比装进矩形，居中）
    if (!failed) {
        fz_try(ctx) {
            pdf_obj* imgRef = pdf_add_image(ctx, doc, image);
            pdf_obj* pageobj = pdf_lookup_page_obj(ctx, doc, pageIndex);
            PageTransform t = pageTransform(ctx, pageobj);
            const double dispW = double(t.dispbox.x1 - t.dispbox.x0);
            const double dispH = double(t.dispbox.y1 - t.dispbox.y0);

            const double boxW = rect.x1 - rect.x0;
            const double boxH = rect.y1 - rect.y0;
            const double imgW = std::max(1.0, double(image->w));
            const double imgH = std::max(1.0, double(image->h));
            const double scale = std::min(boxW / imgW, boxH / imgH);
            const double drawW = imgW * scale;
            const double drawH = imgH * scale;
            const double x = rect.x0 + (boxW - drawW) / 2.0;
            const double top = rect.y0 + (boxH - drawH) / 2.0;

            fz_buffer* buf = fz_new_buffer(ctx, 512);
            // 白底：form 内用的是页面用户空间（y 向上）
            fz_append_printf(ctx, buf, "q 1 1 1 rg %.2f %.2f %.2f %.2f re f Q\n",
                             rect.x0 - 0.6, std::max(0.0, dispH - rect.y1 - 0.6),
                             boxW + 1.2, boxH + 1.2);
            // form 空间 y 向上：图片左下角 = dispH - (top + drawH)
            fz_append_printf(ctx, buf, "q %.2f 0 0 %.2f %.2f %.2f cm /PwImg Do Q\n", drawW, drawH,
                             x, std::max(0.0, dispH - (top + drawH)));

            pdf_obj* form = pdf_new_dict(ctx, doc, 10);
            pdf_dict_put(ctx, form, PDF_NAME(Type), PDF_NAME(XObject));
            pdf_dict_put(ctx, form, PDF_NAME(Subtype), PDF_NAME(Form));
            pdf_obj* bbox = pdf_new_array(ctx, doc, 4);
            pdf_array_push_real(ctx, bbox, 0);
            pdf_array_push_real(ctx, bbox, 0);
            pdf_array_push_real(ctx, bbox, dispW);
            pdf_array_push_real(ctx, bbox, dispH);
            pdf_dict_put_drop(ctx, form, PDF_NAME(BBox), bbox);

            pdf_obj* res = pdf_new_dict(ctx, doc, 2);
            pdf_obj* xobjs = pdf_new_dict(ctx, doc, 2);
            pdf_dict_puts(ctx, xobjs, "PwImg", imgRef);
            pdf_dict_put_drop(ctx, res, PDF_NAME(XObject), xobjs);
            pdf_dict_put(ctx, form, PDF_NAME(Resources), res);

            // 上面的 cm / re 已经按用户空间写好，Matrix 保持恒等即可
            pdf_obj* mtx = pdf_new_array(ctx, doc, 6);
            pdf_array_push_real(ctx, mtx, 1);
            pdf_array_push_real(ctx, mtx, 0);
            pdf_array_push_real(ctx, mtx, 0);
            pdf_array_push_real(ctx, mtx, 1);
            pdf_array_push_real(ctx, mtx, 0);
            pdf_array_push_real(ctx, mtx, 0);
            pdf_dict_put_drop(ctx, form, PDF_NAME(Matrix), mtx);
            (void)t;

            pdf_obj* xobj = pdf_add_stream(ctx, doc, buf, form, 1);
            pdf_drop_obj(ctx, form);
            fz_drop_buffer(ctx, buf);
            pdf_drop_obj(ctx, res);
            pdf_drop_obj(ctx, imgRef);

            pdf_obj* pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
            if (!pdf_is_dict(ctx, pres)) {
                pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Resources), pdf_new_dict(ctx, doc, 2));
                pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
            }
            pdf_obj* pxo = pdf_dict_gets(ctx, pres, "XObject");
            if (!pdf_is_dict(ctx, pxo)) {
                pdf_dict_put_drop(ctx, pres, PDF_NAME(XObject), pdf_new_dict(ctx, doc, 2));
                pxo = pdf_dict_gets(ctx, pres, "XObject");
            }
            char name[32] = "PwReplaceImg";
            int suffix = 0;
            while (pdf_dict_gets(ctx, pxo, name) != nullptr) {
                std::snprintf(name, sizeof(name), "PwReplaceImg%d", ++suffix);
            }
            pdf_dict_puts(ctx, pxo, name, xobj);
            pdf_drop_obj(ctx, xobj);

            std::string post = "Q\nq /" + std::string(name) + " Do Q\n";
            pdf_obj* preStream = addOpsStream(ctx, doc, "q\n");
            pdf_obj* layerStream = addOpsStream(ctx, doc, post);
            pdf_obj* contents = pdf_dict_get(ctx, pageobj, PDF_NAME(Contents));
            if (pdf_is_array(ctx, contents)) {
                pdf_array_insert_drop(ctx, contents, preStream, 0);
                pdf_array_push_drop(ctx, contents, layerStream);
            } else {
                pdf_obj* arr = pdf_new_array(ctx, doc, 3);
                pdf_array_push_drop(ctx, arr, preStream);
                if (contents != nullptr) pdf_array_push(ctx, arr, contents);
                pdf_array_push_drop(ctx, arr, layerStream);
                pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Contents), arr);
            }

            pdf_write_options wo = writeOptions();
            savePdfDocU8(ctx, doc, output, &wo);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    if (image != nullptr) fz_drop_image(ctx, image);
    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, msg);
    return Status::success();
}

// 图片水印：骨架与 writeWatermarked 完全一致（graft 原页 → 独立内容流 → 封成 Form XObject
// 追加到 /Contents），差别只在内容流里画的是图片（fz_fill_image）而不是文字。
// scale 是水印宽度占页面宽度的比例；tile=true 时按网格平铺。
Status writeImageWatermarked(fz_context* ctx, const fs::path& input, const fs::path& output,
                             const fs::path& imagePath, float opacity, float scale, bool tile,
                             const std::string& password) {
    char msg[512] = {0};
    bool failed = false;

    pdf_document* dst = nullptr;
    pdf_document* src = nullptr;
    pdf_graft_map* graft_map = nullptr;
    fz_image* image = nullptr;
    pdf_obj* imgObj = nullptr;

    fz_try(ctx) { dst = pdf_create_document(ctx); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed || dst == nullptr) {
        if (dst != nullptr) pdf_drop_document(ctx, dst);
        return Status::error(ErrorCode::IoError, failed ? msg : pw::i18n::t("无法创建输出 PDF"));
    }

    fz_try(ctx) { src = openPdfDocU8(ctx, input); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed || src == nullptr) {
        if (src != nullptr) pdf_drop_document(ctx, src);
        pdf_drop_document(ctx, dst);
        return Status::error(ErrorCode::IoError, failed ? msg : pw::i18n::t("无法打开源 PDF"));
    }

    int total = 0;
    fz_try(ctx) {
        if (pdf_needs_password(ctx, src) != 0) {
            if (!pdf_authenticate_password(ctx, src, password.c_str())) {
                std::snprintf(msg, sizeof(msg), "%s",
                              password.empty() ? pw::i18n::t("文档已加密，需要密码") : pw::i18n::t("文档已加密，密码错误"));
                failed = true;
            }
        }
        if (!failed) {
            total = pdf_count_pages(ctx, src);
            // 与文字版相同：整份文档共用一个 graft map，源页资源只拷一次
            graft_map = pdf_new_graft_map(ctx, dst);
            image = loadImageU8(ctx, imagePath);
            // 图片只嵌入一次（整份文档共用一个 image XObject），
            // 否则平铺时每一格都会复制一份像素数据，输出能涨到几十 MB。
            if (image != nullptr) imgObj = pdf_add_image(ctx, dst, image);
        }
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }

    if (!failed && image == nullptr) {
        failed = true;
        std::snprintf(msg, sizeof(msg), pw::i18n::t("无法读取水印图片: %s"), fsUtf8(imagePath).c_str());
    }

    // 图片宽高比（fz_image 的 w/h 是像素尺寸，与 DPI 无关，只用比例）
    const float aspect = (image != nullptr && image->w > 0)
                             ? static_cast<float>(image->h) / static_cast<float>(image->w)
                             : 1.0f;

    for (int i = 0; !failed && i < total; ++i) {
        pdf_obj* pageobj = nullptr;
        pdf_obj* res = nullptr;
        fz_buffer* buf = nullptr;
        fz_rect mediabox = fz_empty_rect;
        fz_rect dispbox = fz_empty_rect;
        fz_matrix pageCtm = fz_identity;

        fz_try(ctx) {
            pdf_graft_mapped_page(ctx, graft_map, -1, src, i);
            pageobj = pdf_lookup_page_obj(ctx, dst, i);
            pdf_page_obj_transform(ctx, pageobj, &mediabox, &pageCtm);
            dispbox = fz_transform_rect(mediabox, pageCtm);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (failed) break;

        if (fz_is_empty_rect(dispbox) || fz_is_infinite_rect(dispbox) ||
            dispbox.x1 - dispbox.x0 < 1 || dispbox.y1 - dispbox.y0 < 1) {
            mediabox = fz_make_rect(0, 0, 595, 842);
            dispbox = fz_make_rect(0, 0, 595, 842);
            pageCtm = fz_identity;
        }

        // 用页面用户空间（y 向上）手写内容流：每格一条 cm + Do，
        // 整份文档只嵌一份 image XObject，平铺再多也不复制像素数据。
        const fz_matrix inv = fz_invert_matrix(pageCtm);
        const float pw = dispbox.x1 - dispbox.x0;
        const float ph = dispbox.y1 - dispbox.y0;
        float wmW = pw * scale;
        float wmH = wmW * aspect;
        // 长条图兜底：高度不许超过页高的 90%，超了按高度反算宽度
        if (ph > 0 && wmH > ph * 0.9f) {
            wmH = ph * 0.9f;
            wmW = (aspect > 0) ? wmH / aspect : wmH;
        }

        fz_try(ctx) {
            res = pdf_new_dict(ctx, dst, 2);
            pdf_obj* xo = pdf_new_dict(ctx, dst, 1);
            pdf_dict_puts(ctx, xo, "PwImg", imgObj);
            pdf_dict_put_drop(ctx, res, PDF_NAME(XObject), xo);
            buf = fz_new_buffer(ctx, 512);

            // 显示空间的矩形折回 PDF 用户空间后再写 cm（/Rotate 页面同样成立）
            auto stamp = [&](float x, float y) {
                fz_rect u = fz_transform_rect(fz_make_rect(x, y, x + wmW, y + wmH), inv);
                const float ux0 = std::min(u.x0, u.x1);
                const float ux1 = std::max(u.x0, u.x1);
                const float uy0 = std::min(u.y0, u.y1);
                const float uy1 = std::max(u.y0, u.y1);
                fz_append_printf(ctx, buf, "q /GS0 gs %.4f 0 0 %.4f %.4f %.4f cm /PwImg Do Q\n",
                                 ux1 - ux0, uy1 - uy0, ux0, uy0);
            };

            if (tile) {
                const float stepX = std::max(wmW * 1.6f, 8.0f);
                const float stepY = std::max(wmH * 1.6f, 8.0f);
                for (float y = dispbox.y0; y + wmH <= dispbox.y1 + 0.01f; y += stepY) {
                    for (float x = dispbox.x0; x + wmW <= dispbox.x1 + 0.01f; x += stepX) {
                        stamp(x, y);
                    }
                }
            } else {
                stamp(dispbox.x0 + (pw - wmW) * 0.5f, dispbox.y0 + (ph - wmH) * 0.5f);
            }

            // 透明度靠 ExtGState 的 /ca：每个 Do 前挂一次 /GS0 gs，PNG 自带 alpha 也保留
            pdf_obj* gstate = pdf_new_dict(ctx, dst, 1);
            pdf_dict_put_real(ctx, gstate, PDF_NAME(ca), opacity);
            pdf_obj* eg = pdf_new_dict(ctx, dst, 1);
            pdf_dict_puts(ctx, eg, "GS0", gstate);
            pdf_dict_put_drop(ctx, res, PDF_NAME(ExtGState), eg);
            pdf_drop_obj(ctx, gstate);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }

        // 与文字版同样封成自带 /Resources 的 Form XObject，页面只多一个 /XObject 项
        if (!failed) {
            fz_try(ctx) {
                pdf_obj* form = pdf_new_dict(ctx, dst, 6);
                pdf_dict_put(ctx, form, PDF_NAME(Type), PDF_NAME(XObject));
                pdf_dict_put(ctx, form, PDF_NAME(Subtype), PDF_NAME(Form));
                pdf_obj* bbox = pdf_new_array(ctx, dst, 4);
                pdf_array_push_real(ctx, bbox, mediabox.x0);
                pdf_array_push_real(ctx, bbox, mediabox.y0);
                pdf_array_push_real(ctx, bbox, mediabox.x1);
                pdf_array_push_real(ctx, bbox, mediabox.y1);
                pdf_dict_put_drop(ctx, form, PDF_NAME(BBox), bbox);
                pdf_dict_put(ctx, form, PDF_NAME(Resources), res);

                pdf_obj* xobj = pdf_add_stream(ctx, dst, buf, form, 1);
                pdf_drop_obj(ctx, form);

                pdf_obj* pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
                if (!pdf_is_dict(ctx, pres)) {
                    pres = pdf_new_dict(ctx, dst, 2);
                    pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Resources), pres);
                    pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
                }
                pdf_obj* pxo = pdf_dict_gets(ctx, pres, "XObject");
                if (!pdf_is_dict(ctx, pxo)) {
                    pdf_dict_put_drop(ctx, pres, PDF_NAME(XObject), pdf_new_dict(ctx, dst, 2));
                    pxo = pdf_dict_gets(ctx, pres, "XObject");
                }
                char name[32] = "PwImgWm";
                int suffix = 0;
                while (pdf_dict_gets(ctx, pxo, name) != nullptr) {
                    std::snprintf(name, sizeof(name), "PwImgWm%d", ++suffix);
                }
                pdf_dict_puts(ctx, pxo, name, xobj);
                pdf_drop_obj(ctx, xobj);

                std::string post = "Q\nq /" + std::string(name) + " Do Q\n";
                pdf_obj* preStream = addOpsStream(ctx, dst, "q\n");
                pdf_obj* wmStream = addOpsStream(ctx, dst, post);

                pdf_obj* contents = pdf_dict_get(ctx, pageobj, PDF_NAME(Contents));
                if (pdf_is_array(ctx, contents)) {
                    pdf_array_insert_drop(ctx, contents, preStream, 0);
                    pdf_array_push_drop(ctx, contents, wmStream);
                } else {
                    pdf_obj* arr = pdf_new_array(ctx, dst, 3);
                    pdf_array_push_drop(ctx, arr, preStream);
                    if (contents != nullptr) pdf_array_push(ctx, arr, contents);
                    pdf_array_push_drop(ctx, arr, wmStream);
                    pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Contents), arr);
                }
            }
            fz_catch(ctx) {
                std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
                failed = true;
            }
        }

        if (buf != nullptr) fz_drop_buffer(ctx, buf);
        if (res != nullptr) pdf_drop_obj(ctx, res);
    }

    if (imgObj != nullptr) pdf_drop_obj(ctx, imgObj);

    if (!failed) {
        pdf_write_options opts = writeOptions();
        fz_try(ctx) { savePdfDocU8(ctx, dst, output, &opts); }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }

    if (image != nullptr) fz_drop_image(ctx, image);

    if (graft_map != nullptr) pdf_drop_graft_map(ctx, graft_map);
    pdf_drop_document(ctx, src);
    pdf_drop_document(ctx, dst);

    if (failed) return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : pw::i18n::t("图片水印写入失败"));
    return Status::success();
}

// ---------------------------------------------------------------------------
// 红敏脱敏：把每页文字拆成“码位 + 外接框”，规则命中后做真删除 + 压黑块
// ---------------------------------------------------------------------------
//
// 为什么要真删而不是白（黑）框覆盖：框只是叠在页面上的一个矩形，原文字还在
// 内容流里，选中 / 复制 / 搜索照样能拿到。这里用 sanitize filter 递归遍历页面与
// Form XObject，把与命中框相交的字形整个丢掉，再把黑块作为独立内容流追加到页尾。
// 注意：pdf_redact_page 在这版 MuPDF 上只画黑块、原文字仍留在内容流里，
// 直接用它做的“脱敏”是不安全的，所以不走它。

void collectPageCells(fz_stext_page* stext, std::vector<redact_detail::Cell>* out) {
    for (fz_stext_block* block = stext->first_block; block != nullptr; block = block->next) {
        if (block->type != FZ_STEXT_BLOCK_TEXT) continue;
        for (fz_stext_line* line = block->u.t.first_line; line != nullptr; line = line->next) {
            // 行间插换行：号码 / 邮箱不会被拼到下一行去
            if (!out->empty()) {
                redact_detail::Cell nl;
                nl.cp = U'\n';
                out->push_back(nl);
            }
            fz_rect prev = fz_empty_rect;
            for (fz_stext_char* ch = line->first_char; ch != nullptr; ch = ch->next) {
                if (ch->c <= 0) continue;
                // stext 的 quad 已经是显示空间（与 searchTextInDoc 一致，不能再乘 ctm）
                const fz_rect dr = fz_rect_from_quad(ch->quad);
                if (!fz_is_empty_rect(prev)) {
                    const double gap = double(dr.x0) - double(prev.x1);
                    if (gap > double(ch->size) * 0.28 && gap < double(ch->size) * 3.0) {
                        redact_detail::Cell sp;
                        sp.cp = U' ';
                        sp.rect = rectFromFz(fz_make_rect(prev.x1, dr.y0, dr.x0, dr.y1));
                        sp.hasRect = true;
                        out->push_back(sp);
                    }
                }
                redact_detail::Cell c;
                c.cp = static_cast<char32_t>(ch->c);
                c.rect = rectFromFz(dr);
                c.hasRect = true;
                out->push_back(c);
                prev = dr;
            }
        }
    }
}

// 每个命中框都在显示空间（与 stext 一致）；filter 回调里的 bbox 是字形空间，
// 先 trm 再 ctm 才落到显示空间。
struct RedactFilterCtx {
    const std::vector<fz_rect>* boxes = nullptr;
    int removed = 0;
};

int redactTextFilter(fz_context*, void* opaque, int*, int, fz_matrix trm, fz_matrix ctm,
                     fz_rect bbox) {
    auto* c = static_cast<RedactFilterCtx*>(opaque);
    const fz_rect disp = fz_transform_rect(bbox, fz_concat(trm, ctm));
    for (const fz_rect& box : *c->boxes) {
        if (!fz_is_empty_rect(fz_intersect_rect(disp, box))) {
            ++c->removed;
            return 1;  // 1 = 删掉这个字形
        }
    }
    return 0;
}

// 黑块直接画进页面内容流（用户空间，y 向上），不依赖批注：批注可以被删掉/隐藏。
std::string blackBoxOps(const std::vector<fz_rect>& userBoxes) {
    std::string ops = "q\n0 0 0 rg\n";
    char line[128];
    for (const fz_rect& r : userBoxes) {
        const double w = r.x1 - r.x0;
        const double h = r.y1 - r.y0;
        if (w <= 0 || h <= 0) continue;
        std::snprintf(line, sizeof(line), "%.3f %.3f %.3f %.3f re f\n", r.x0, r.y0, w, h);
        ops += line;
    }
    ops += "Q\n";
    return ops;
}

Status writeRedacted(fz_context* ctx, const fs::path& input, const fs::path& output,
                     const RedactOptions& options, const std::string& password,
                     RedactReport* report) {
    RedactReport local;
    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;

    fz_try(ctx) { doc = openPdfForEdit(ctx, input, password); }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) return Status::error(ErrorCode::IoError, msg);
    if (doc == nullptr) return Status::error(ErrorCode::IoError, pw::i18n::t("无法打开源 PDF"));

    const int pageCount = pdf_count_pages(ctx, doc);
    for (int i = 0; i < pageCount && !failed; ++i) {
        fz_page* pg = nullptr;
        fz_stext_page* stext = nullptr;
        fz_try(ctx) {
            pg = fz_load_page(ctx, reinterpret_cast<fz_document*>(doc), i);
            stext = fz_new_stext_page_from_page(ctx, pg, nullptr);
        }
        fz_catch(ctx) { stext = nullptr; }
        if (pg != nullptr) fz_drop_page(ctx, pg);
        if (stext == nullptr) continue;

        std::vector<redact_detail::Cell> cells;
        collectPageCells(stext, &cells);
        fz_drop_stext_page(ctx, stext);

        const std::vector<redact_detail::Match> matches =
            redact_detail::detectSensitive(cells, options.kinds);
        if (matches.empty()) continue;

        std::vector<RectD> boxes;
        int phone = 0, idCard = 0, bankCard = 0, passport = 0, email = 0, address = 0;
        for (const redact_detail::Match& m : matches) {
            RectD box;
            bool has = false;
            for (std::size_t k = m.begin; k < m.end && k < cells.size(); ++k) {
                if (!cells[k].hasRect) continue;
                const RectD& r = cells[k].rect;
                if (!has) {
                    box = r;
                    has = true;
                } else {
                    box.x0 = std::min(box.x0, r.x0);
                    box.y0 = std::min(box.y0, r.y0);
                    box.x1 = std::max(box.x1, r.x1);
                    box.y1 = std::max(box.y1, r.y1);
                }
            }
            if (!has || box.width() < 0.5 || box.height() < 0.5) continue;

            // 黑块四周留一点余量，避免字边 / 下划线露在外面
            box.x0 -= 0.8;
            box.y0 -= 0.6;
            box.x1 += 0.8;
            box.y1 += 0.6;
            boxes.push_back(box);

            switch (m.kind) {
                case RedactPhone: ++phone; break;
                case RedactIdCard: ++idCard; break;
                case RedactBankCard: ++bankCard; break;
                case RedactPassport: ++passport; break;
                case RedactEmail: ++email; break;
                case RedactAddress: ++address; break;
                default: break;
            }
        }
        if (boxes.empty()) continue;

        // 命中框统一换到 PDF 用户空间：filter 回调拿到的 ctm 是“内容空间 → 用户空间”，
        // 黑块也直接按用户空间画进内容流。
        std::vector<fz_rect> userBoxes;
        userBoxes.reserve(boxes.size());
        pdf_page* page = nullptr;
        RedactFilterCtx filterCtx;
        int removed = 0;
        fz_try(ctx) {
            page = pdf_load_page(ctx, doc, i);
            const PageTransform t = pageTransform(ctx, pdf_lookup_page_obj(ctx, doc, i));
            for (const RectD& r : boxes) {
                // t.ctm 按 MuPDF 头文件是 fitz(显示) → PDF(用户)，正是这里要的方向；
                // rectToUser 用的是逆矩阵，只在无旋转页面上与之等价。
                userBoxes.push_back(fz_transform_rect(fz_make_rect(r.x0, r.y0, r.x1, r.y1), t.ctm));
            }
            filterCtx.boxes = &userBoxes;

            // 用 sanitize filter 递归删字形：pdf_redact_page 在这版 MuPDF 上只画黑块、
            // 实际没把文字从内容流里删掉，不能拿来当脱敏用。
            pdf_sanitize_filter_options sopts = {};
            sopts.opaque = &filterCtx;
            sopts.text_filter = redactTextFilter;
            pdf_filter_factory factories[2] = {{pdf_new_sanitize_filter, &sopts},
                                               {nullptr, nullptr}};
            pdf_filter_options fopts = {};
            fopts.recurse = 1;  // 文字可能藏在 Form XObject 里，必须递归
            fopts.instance_forms = 1;  // 每页单独过滤一份，别把共享的 Form 改到别的页
            fopts.filters = factories;
            pdf_filter_page_contents(ctx, doc, page, &fopts);
            removed = filterCtx.removed;

            // 黑块追加成独立内容流，压在页面最上层
            pdf_obj* pageobj = pdf_lookup_page_obj(ctx, doc, i);
            pdf_obj* boxStream = addOpsStream(ctx, doc, blackBoxOps(userBoxes));
            pdf_obj* contents = pdf_dict_get(ctx, pageobj, PDF_NAME(Contents));
            if (pdf_is_array(ctx, contents)) {
                pdf_array_push_drop(ctx, contents, boxStream);
            } else {
                pdf_obj* arr = pdf_new_array(ctx, doc, 2);
                if (contents != nullptr) pdf_array_push(ctx, arr, contents);
                pdf_array_push_drop(ctx, arr, boxStream);
                pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Contents), arr);
            }
        }
        fz_always(ctx) {
            if (page != nullptr) pdf_drop_page(ctx, page);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (failed) break;
        if (removed <= 0) {
            std::snprintf(msg, sizeof(msg), pw::i18n::t("第 %d 页脱敏没有生效"), i + 1);
            failed = true;
            break;
        }

        ++local.pages;
        local.total += static_cast<int>(boxes.size());
        local.phone += phone;
        local.idCard += idCard;
        local.bankCard += bankCard;
        local.passport += passport;
        local.email += email;
        local.address += address;
    }

    // 一处都没命中：不写文件，让调用方按“未发现敏感信息”处理
    if (!failed && local.total > 0) {
        fz_try(ctx) {
            pdf_write_options wo = writeOptions();
            savePdfDocU8(ctx, doc, output, &wo);
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
    }
    pdf_drop_document(ctx, doc);

    if (failed) return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : pw::i18n::t("脱敏失败"));
    if (report != nullptr) *report = local;
    return Status::success();
}

// ---------------------------------------------------------------------------
// 手写签名 / 印章：把一张图片叠在页面内容之上（不铺白底、不抹原文）
// -------------------------------------------------------------------
// 落位算法：
//   1. 按 keepAspect 在显示空间里算出图片实际占的矩形（等比 = contain 到选框并居中）；
//   2. 需要旋转就把这个矩形的左上 / 右上 / 左下三个角绕**选框中心**转
//      （显示空间 y 向下，正角度就是视觉上的顺时针）；
//   3. 三个角乘 inv(pageCtm) 换成页面用户空间，组成 cm 的 a b c d e f。
//      图片 XObject 的坐标范围就是单位正方形，所以带 /Rotate 90/180 的页面、
//      CropBox 不从 (0,0) 开始的页面都不用特殊处理。
//      注意图片空间的原点在**左下角**（v=0 是图片最后一行、v=1 是首行），
//      所以 cm 的原点必须落在选框的左下角，c/d 由底边指向顶边；
//      原点放在左上角会让整个签名上下镜像（笔画看着像"倒过来"）。
// 只往 /Contents 末尾追加一段 "q … cm /Name Do Q"（前面再垫一个 q、后面收一个 Q，
// 防止原内容里没闭合的 q 把我们的 CTM 带歪），原有内容一个字节都不改。
Status writeImageStamp(fz_context* ctx, const fs::path& input, const fs::path& output,
                       const ImageStampSpec& spec, const std::string& password) {
    if (spec.rect.empty()) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("签名区域为空，先框选一个位置"));
    }
    if (spec.imagePath.empty()) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有指定签名图片"));
    }

    char msg[512] = {0};
    bool failed = false;
    pdf_document* doc = nullptr;
    fz_image* image = nullptr;

    fz_try(ctx) {
        doc = openPdfForEdit(ctx, input, password);
        const int pageCount = pdf_count_pages(ctx, doc);
        if (spec.page < 0 || spec.page >= pageCount) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "%s %d（0..%d）", pw::i18n::t("页码超出范围："), spec.page,
                     pageCount - 1);
        }
        image = loadImageU8(ctx, spec.imagePath);
        if (image == nullptr || image->w <= 0 || image->h <= 0) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "%s", pw::i18n::t("签名图片读不出来（支持 PNG / JPG / BMP）"));
        }
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }
    if (failed) {
        if (image != nullptr) fz_drop_image(ctx, image);
        if (doc != nullptr) pdf_drop_document(ctx, doc);
        return Status::error(ErrorCode::InvalidArgument, msg);
    }

    fz_try(ctx) {
        pdf_obj* pageobj = pdf_lookup_page_obj(ctx, doc, spec.page);
        const PageTransform t = pageTransform(ctx, pageobj);

        const double boxW = spec.rect.width();
        const double boxH = spec.rect.height();
        double drawW = boxW;
        double drawH = boxH;
        if (spec.keepAspect) {
            const double imgW = std::max(1.0, double(image->w));
            const double imgH = std::max(1.0, double(image->h));
            const double s = std::min(boxW / imgW, boxH / imgH);
            drawW = imgW * s;
            drawH = imgH * s;
        }
        const double left = spec.rect.x0 + (boxW - drawW) * 0.5;
        const double top = spec.rect.y0 + (boxH - drawH) * 0.5;

        // 绕选框中心旋转（显示空间，y 向下）
        const double cx = spec.rect.x0 + boxW * 0.5;
        const double cy = spec.rect.y0 + boxH * 0.5;
        const double rad = spec.rotateDeg * 3.14159265358979323846 / 180.0;
        const double cs = std::cos(rad);
        const double sn = std::sin(rad);
        auto rotatePoint = [&](double x, double y) {
            const double dx = x - cx;
            const double dy = y - cy;
            return fz_make_point(float(cx + dx * cs - dy * sn), float(cy + dx * sn + dy * cs));
        };
        const fz_point dispUL = rotatePoint(left, top);
        const fz_point dispUR = rotatePoint(left + drawW, top);
        const fz_point dispLL = rotatePoint(left, top + drawH);

        // 显示空间 → 页面用户空间
        const fz_point ul = fz_transform_point(dispUL, t.inv);
        const fz_point ur = fz_transform_point(dispUR, t.inv);
        const fz_point ll = fz_transform_point(dispLL, t.inv);
        // 第四角（右下）由平行四边形推出：lr = ur + ll - ul
        fz_point lr{};
        lr.x = ur.x + ll.x - ul.x;
        lr.y = ur.y + ll.y - ul.y;
        // 图片空间原点在左下角：e f 取 ll，a b 沿底边（ll→lr），c d 沿左边（ll→ul）
        const fz_matrix place = fz_make_matrix(lr.x - ll.x, lr.y - ll.y, ul.x - ll.x, ul.y - ll.y, ll.x,
                                               ll.y);

        pdf_obj* imgRef = pdf_add_image(ctx, doc, image);
        pdf_obj* pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
        if (!pdf_is_dict(ctx, pres)) {
            pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Resources), pdf_new_dict(ctx, doc, 2));
            pres = pdf_dict_get(ctx, pageobj, PDF_NAME(Resources));
        }
        pdf_obj* pxo = pdf_dict_gets(ctx, pres, "XObject");
        if (!pdf_is_dict(ctx, pxo)) {
            pdf_dict_put_drop(ctx, pres, PDF_NAME(XObject), pdf_new_dict(ctx, doc, 2));
            pxo = pdf_dict_gets(ctx, pres, "XObject");
        }
        char imgName[32] = "PwSignImg";
        int suffix = 0;
        while (pdf_dict_gets(ctx, pxo, imgName) != nullptr) {
            std::snprintf(imgName, sizeof(imgName), "PwSignImg%d", ++suffix);
        }
        pdf_dict_puts(ctx, pxo, imgName, imgRef);
        pdf_drop_obj(ctx, imgRef);

        // 半透明签名：/ca（填充）与 /CA（描边）都要设，阅读器对图片用的是 /ca
        double opacity = spec.opacity;
        if (!(opacity >= 0.0)) opacity = 1.0;  // NaN 兜底
        if (opacity < 0.0) opacity = 0.0;
        if (opacity > 1.0) opacity = 1.0;
        std::string gsRef;
        if (opacity < 0.999) {
            pdf_obj* pegs = pdf_dict_get(ctx, pres, PDF_NAME(ExtGState));
            if (!pdf_is_dict(ctx, pegs)) {
                pdf_dict_put_drop(ctx, pres, PDF_NAME(ExtGState), pdf_new_dict(ctx, doc, 2));
                pegs = pdf_dict_get(ctx, pres, PDF_NAME(ExtGState));
            }
            char gsName[32] = "PwSignGs";
            int gsSuffix = 0;
            while (pdf_dict_gets(ctx, pegs, gsName) != nullptr) {
                std::snprintf(gsName, sizeof(gsName), "PwSignGs%d", ++gsSuffix);
            }
            pdf_obj* gs = pdf_new_dict(ctx, doc, 4);
            pdf_dict_put(ctx, gs, PDF_NAME(Type), PDF_NAME(ExtGState));
            pdf_dict_put_real(ctx, gs, PDF_NAME(ca), float(opacity));
            pdf_dict_put_real(ctx, gs, PDF_NAME(CA), float(opacity));
            pdf_dict_puts(ctx, pegs, gsName, gs);
            pdf_drop_obj(ctx, gs);
            gsRef = std::string(" /") + gsName + " gs";
        }

        char ops[512];
        std::snprintf(ops, sizeof(ops),
                      "Q\nq%s %.5f %.5f %.5f %.5f %.5f %.5f cm /%s Do Q\n", gsRef.c_str(), place.a,
                      place.b, place.c, place.d, place.e, place.f, imgName);
        pdf_obj* preStream = addOpsStream(ctx, doc, "q\n");
        pdf_obj* layerStream = addOpsStream(ctx, doc, ops);
        pdf_obj* contents = pdf_dict_get(ctx, pageobj, PDF_NAME(Contents));
        if (pdf_is_array(ctx, contents)) {
            pdf_array_insert_drop(ctx, contents, preStream, 0);
            pdf_array_push_drop(ctx, contents, layerStream);
        } else {
            pdf_obj* arr = pdf_new_array(ctx, doc, 3);
            pdf_array_push_drop(ctx, arr, preStream);
            if (contents != nullptr) pdf_array_push(ctx, arr, contents);
            pdf_array_push_drop(ctx, arr, layerStream);
            pdf_dict_put_drop(ctx, pageobj, PDF_NAME(Contents), arr);
        }

        pdf_write_options wo = writeOptions();
        savePdfDocU8(ctx, doc, output, &wo);
    }
    fz_catch(ctx) {
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
        failed = true;
    }

    fz_drop_image(ctx, image);
    pdf_drop_document(ctx, doc);
    if (failed) return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : pw::i18n::t("插入签名失败"));
    return Status::success();
}

class MuPdfBackend : public IPdfBackend {
public:
    explicit MuPdfBackend(const Config& config) : maxSide_(config.renderMaxSide) {}

    std::string name() const override { return "mupdf"; }
    bool available() const override { return true; }

    Result<std::shared_ptr<IPdfDocument>> open(const fs::path& path,
                                               const std::string& password) override {
        std::error_code ec;
        if (!existsLong(path)) {
            return Status::error(ErrorCode::IoError, pw::i18n::t("文件不存在: ") + fsUtf8(path));
        }

        fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
        if (ctx == nullptr) return Status::error(ErrorCode::Internal, pw::i18n::t("无法创建 MuPDF 上下文"));

        fz_document* doc = nullptr;
        char msg[512] = {0};
        bool failed = false;
        bool encrypted = false;
        fz_try(ctx) {
            fz_register_document_handlers(ctx);
            doc = openAnyDocU8(ctx, path);
            if (doc != nullptr && fz_needs_password(ctx, doc)) {
                encrypted = true;
                if (password.empty()) {
                    failed = true;
                    std::snprintf(msg, sizeof(msg),
                                  pw::i18n::t("文档已加密，需要密码（open() 的 password 参数 / CLI --password / C ABI pw_set_pdf_password）"));
                } else if (fz_authenticate_password(ctx, doc, password.c_str()) == 0) {
                    failed = true;
                    std::snprintf(msg, sizeof(msg), pw::i18n::t("文档已加密，密码错误"));
                }
            }
        }
        fz_catch(ctx) {
            std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
            failed = true;
        }
        if (failed || doc == nullptr) {
            if (doc != nullptr) fz_drop_document(ctx, doc);
            fz_drop_context(ctx);
            return Status::error(ErrorCode::IoError, msg);
        }

        auto document = std::make_shared<MuPdfDocument>(ctx, doc, maxSide_);
        DocumentInfo info;
        info.pageCount = 0;
        info.encrypted = encrypted;
        fz_try(ctx) { info.pageCount = fz_count_pages(ctx, doc); }
        fz_catch(ctx) { info.pageCount = 0; }
        info.title = fsUtf8(path.filename());
        info.backendName = "mupdf";
        document->setInfo(info);
        return std::shared_ptr<IPdfDocument>(document);
    }

    Status merge(const std::vector<fs::path>& inputs, const fs::path& output) override {
        if (inputs.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入列表为空"));
        return withContext([&](fz_context* ctx) -> Status {
            // 页数上限给足，等于“把 inputs 里所有页全部 graft 过来”
            return writeGraftedRange(ctx, inputs, output, 0, std::numeric_limits<int>::max());
        });
    }

    Status split(const fs::path& input, const fs::path& outDir, int pagesPerFile,
                 const std::string& password) override {
        if (pagesPerFile <= 0) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("pagesPerFile 必须 > 0"));
        std::error_code ec;
        fs::create_directories(outDir, ec);
        return withContext([&](fz_context* ctx) -> Status {
            pdf_document* doc = nullptr;
            char msg[512] = {0};
            bool failed = false;
            int total = 0;
            std::string why;
            fz_try(ctx) { doc = openPdfDocU8(ctx, input); }
            fz_catch(ctx) {
                std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
                failed = true;
            }
            if (!failed && doc == nullptr) {
                std::snprintf(msg, sizeof(msg), "%s", pw::i18n::t("无法打开源 PDF"));
                failed = true;
            }
            // 加密件：密码为空报“需要密码”，密码不对报“密码错误”，都在读页数之前说清楚
            if (!failed && !authenticatePdf(ctx, doc, password, &why)) {
                std::snprintf(msg, sizeof(msg), "%s", why.c_str());
                failed = true;
            }
            if (!failed) {
                fz_try(ctx) { total = pdf_count_pages(ctx, doc); }
                fz_catch(ctx) {
                    std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
                    failed = true;
                }
            }
            if (doc != nullptr) pdf_drop_document(ctx, doc);
            if (failed) return Status::error(ErrorCode::IoError, msg);

            std::string stem = fsUtf8(input.stem());
            for (int start = 0; start < total; start += pagesPerFile) {
                int count = std::min(pagesPerFile, total - start);
                fs::path out = outDir / (stem + "_p" + std::to_string(start + 1) + "-" +
                                         std::to_string(start + count) + ".pdf");
                Status st = writeGraftedRange(ctx, {input}, out, start, count, password);
                if (!st.ok()) return st;
            }
            return Status::success();
        });
    }

    Status extract(const fs::path& input, const fs::path& output, const std::vector<int>& pages,
                   const std::string& password) override {
        if (pages.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有选中任何页面"));
        return withContext([&](fz_context* ctx) -> Status {
            return writeGraftedPages(ctx, input, output, pages, password);
        });
    }

    Status watermark(const fs::path& input, const fs::path& output, const std::string& text,
                     float opacity, const std::string& position) override {
        if (text.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("水印文本为空"));
        if (opacity < 0.0f) opacity = 0.0f;
        if (opacity > 1.0f) opacity = 1.0f;
        return withContext([&](fz_context* ctx) -> Status {
            return writeWatermarked(ctx, input, output, text, opacity, position);
        });
    }

    Status imageWatermark(const fs::path& input, const fs::path& output, const fs::path& image,
                          float opacity, float scale, bool tile,
                          const std::string& password) override {
        std::error_code ec;
        if (!existsLong(image)) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("水印图片不存在: ") + fsUtf8(image));
        }
        if (opacity < 0.0f) opacity = 0.0f;
        if (opacity > 1.0f) opacity = 1.0f;
        if (scale <= 0.0f) scale = 0.3f;
        if (scale > 1.0f) scale = 1.0f;
        return withContext([&](fz_context* ctx) -> Status {
            return writeImageWatermarked(ctx, input, output, image, opacity, scale, tile, password);
        });
    }

    Status assemble(const std::vector<PageRef>& pages, const fs::path& output,
                    const std::string& password) override {
        if (pages.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输出没有任何页面"));
        return withContext([&](fz_context* ctx) -> Status {
            return writeAssembled(ctx, pages, output, password);
        });
    }

    Status imagesToPdf(const std::vector<ImagePage>& images, const fs::path& output) override {
        if (images.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有输入图片"));
        return withContext([&](fz_context* ctx) -> Status {
            return writeImagesAsPdf(ctx, images, output);
        });
    }

    Status ocr(const fs::path& input, const fs::path& outputPdf, const fs::path& outputTxt,
               const std::string& language, bool generatePdf, bool generateTxt,
               const std::string& password) override {
        if (!generatePdf && !generateTxt) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("至少选择“可检索 PDF”或“纯文本”其中一项"));
        }
        if (generatePdf && outputPdf.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有指定可检索 PDF 的输出路径"));
        }
        if (generateTxt && outputTxt.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有指定纯文本的输出路径"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeOcr(ctx, input, outputPdf, outputTxt, language, generatePdf, generateTxt,
                            password);
        });
    }

    // ---- 编辑与批注类 ----

    Status annotate(const fs::path& input, const fs::path& output,
                    const std::vector<AnnotSpec>& annots, const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeAnnots(ctx, input, output, annots, password);
        });
    }

    Status addLink(const fs::path& input, const fs::path& output, const LinkSpec& link,
                   const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeLink(ctx, input, output, link, password);
        });
    }

    Result<std::vector<AnnotInfo>> listAnnotations(const fs::path& input, int page,
                                                   const std::string& password) override {
        if (input.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Result<std::vector<AnnotInfo>> {
            return listAnnots(ctx, input, page, password);
        });
    }

    Status updateAnnotations(const fs::path& input, const fs::path& output,
                             const std::vector<AnnotEdit>& edits,
                             const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return updateAnnots(ctx, input, output, edits, password);
        });
    }

    Status deleteAnnotations(const fs::path& input, const fs::path& output,
                             const std::vector<int>& ids, const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return deleteAnnots(ctx, input, output, ids, password);
        });
    }

    // ---- 编辑与批注类：表单 ----

    Result<std::vector<FormField>> formFields(const fs::path& input,
                                             const std::string& password) override {
        if (input.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入路径为空"));
        return withContext([&](fz_context* ctx) -> Result<std::vector<FormField>> {
            return readFormFields(ctx, input, password);
        });
    }

    Status fillForm(const fs::path& input, const fs::path& output,
                    const std::vector<FieldValue>& values, const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeFormFill(ctx, input, output, values, password);
        });
    }

    Status createForm(const fs::path& input, const fs::path& output,
                      const std::vector<FieldSpec>& fields, const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeFormCreate(ctx, input, output, fields, password);
        });
    }

    Result<std::vector<TextHit>> findText(const fs::path& input, const std::string& needle, int page,
                                          const std::string& password) override {
        if (input.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入路径为空"));
        return withContext([&](fz_context* ctx) -> Result<std::vector<TextHit>> {
            return readFindText(ctx, input, needle, page, password);
        });
    }

    Status replaceText(const fs::path& input, const fs::path& output, const std::string& find,
                       const std::string& replace, const ReplaceOptions& opts,
                       const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeReplaceText(ctx, input, output, find, replace, opts, password);
        });
    }

    Status replaceImage(const fs::path& input, const fs::path& output, int page, const RectD& rect,
                        const fs::path& imagePath, const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeReplaceImage(ctx, input, output, page, rect, imagePath, password);
        });
    }

    Status stampImage(const fs::path& input, const fs::path& output, const ImageStampSpec& spec,
                      const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeImageStamp(ctx, input, output, spec, password);
        });
    }

    Status redactSensitive(const fs::path& input, const fs::path& output,
                           const RedactOptions& options, const std::string& password,
                           RedactReport* report) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        if (options.kinds == 0) {
            return Status::error(ErrorCode::InvalidArgument,
                                 pw::i18n::t("至少选择一种敏感信息类型"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeRedacted(ctx, input, output, options, password, report);
        });
    }

    Status replaceTextAt(const fs::path& input, const fs::path& output, int page, const RectD& rect,
                         const std::string& text, const ReplaceOptions& opts,
                         const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeTextAtRect(ctx, input, output, page, rect, text, opts, true, password);
        });
    }

    Status addTextAt(const fs::path& input, const fs::path& output, int page, const RectD& rect,
                     const std::string& text, const ReplaceOptions& opts,
                     const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeTextAtRect(ctx, input, output, page, rect, text, opts, false, password);
        });
    }

    Result<std::vector<OutlineItem>> outline(const fs::path& input,
                                             const std::string& password) override {
        if (input.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入路径为空"));
        return withContext([&](fz_context* ctx) -> Result<std::vector<OutlineItem>> {
            return readOutline(ctx, input, password);
        });
    }

    Status setOutline(const fs::path& input, const fs::path& output,
                      const std::vector<OutlineItem>& items,
                      const std::string& password) override {
        if (input.empty() || output.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
        }
        return withContext([&](fz_context* ctx) -> Status {
            return writeOutline(ctx, input, output, items, password);
        });
    }

    Result<std::string> textInRect(const fs::path& input, int page, const RectD& rect,
                                   const std::string& password) override {
        if (input.empty()) return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入路径为空"));
        return withContext([&](fz_context* ctx) -> Result<std::string> {
            return readTextInRect(ctx, input, page, rect, password);
        });
    }

    Result<DocumentMetadata> metadata(const fs::path& path, const std::string& password) override {
        fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
        if (ctx == nullptr) return Status::error(ErrorCode::Internal, pw::i18n::t("无法创建 MuPDF 上下文"));
        bool registered = false;
        fz_try(ctx) {
            fz_register_document_handlers(ctx);
            registered = true;
        }
        fz_catch(ctx) { registered = false; }

        Result<DocumentMetadata> result =
            registered ? readMetadata(ctx, path, password)
                       : Result<DocumentMetadata>(
                             Status::error(ErrorCode::Internal, pw::i18n::t("MuPDF 文档处理器注册失败")));
        fz_drop_context(ctx);
        return result;
    }

    Status setMetadata(const fs::path& input, const fs::path& output, const DocumentMetadata& meta,
                       const std::string& password) override {
        return withContext([&](fz_context* ctx) -> Status {
            return writeMetadata(ctx, input, output, meta, password);
        });
    }

    Status encrypt(const fs::path& input, const fs::path& output, const std::string& userPassword,
                   const std::string& ownerPassword, int permissions,
                   const std::string& readPassword) override {
        if (userPassword.empty() && ownerPassword.empty()) {
            return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("加密至少需要用户密码或所有者密码"));
        }
        // 所有者密码为空时用用户密码兜底：PDF 规范里两种密码不能同时为空
        const std::string owner = ownerPassword.empty() ? userPassword : ownerPassword;
        return withContext([&](fz_context* ctx) -> Status {
            return resaveWithOptions(ctx, input, output, readPassword, [&](pdf_write_options* opts) {
                opts->do_encrypt = PDF_ENCRYPT_AES_128;
                opts->permissions = permissions;
                std::snprintf(opts->upwd_utf8, sizeof(opts->upwd_utf8), "%s", userPassword.c_str());
                std::snprintf(opts->opwd_utf8, sizeof(opts->opwd_utf8), "%s", owner.c_str());
            });
        });
    }

    Status decrypt(const fs::path& input, const fs::path& output,
                   const std::string& password) override {
        return withContext([&](fz_context* ctx) -> Status {
            return resaveWithOptions(ctx, input, output, password, [&](pdf_write_options* opts) {
                opts->do_encrypt = PDF_ENCRYPT_NONE;
            });
        });
    }

    Status compress(const fs::path& input, const fs::path& output,
                    const std::string& password) override {
        return withContext([&](fz_context* ctx) -> Status {
            return resaveWithOptions(ctx, input, output, password, [&](pdf_write_options* opts) {
                opts->do_compress = 1;
                opts->do_compress_images = 1;
                opts->do_compress_fonts = 1;
                opts->do_garbage = 3;   // 去重 + 重新编号
                opts->do_pretty = 0;
            }, /*subsetFonts=*/true);
        });
    }

private:
    // 建上下文 → 跑 fn → 无论结果如何都回收 ctx。
    // 返回类型跟着 fn 走，于是 Status 和 Result<T> 两种都能用。
    template <class Fn>
    auto withContext(Fn&& fn) -> decltype(fn(std::declval<fz_context*>())) {
        using Ret = decltype(fn(std::declval<fz_context*>()));
        fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
        if (ctx == nullptr) {
            return Ret(Status::error(ErrorCode::Internal, pw::i18n::t("无法创建 MuPDF 上下文")));
        }
        bool registered = false;
        fz_try(ctx) {
            fz_register_document_handlers(ctx);
            registered = true;
        }
        fz_catch(ctx) { registered = false; }
        Ret st = registered ? Ret(fn(ctx))
                            : Ret(Status::error(ErrorCode::Internal, pw::i18n::t("MuPDF 文档处理器注册失败")));
        fz_drop_context(ctx);
        return st;
    }

    int maxSide_ = 4096;
};

}  // namespace

std::shared_ptr<IPdfBackend> makeMuPdfBackend(const Config& config) {
    return std::make_shared<MuPdfBackend>(config);
}

// ===========================================================================
// 数字签名
// ---------------------------------------------------------------------------
// 分工：
//   * PDF 结构（新建签名域、外观、占位 /Contents、ByteRange 回填、增量保存）
//     全部交给 MuPDF 的 pdf-signature 实现——它已经把"先写文件、再回填摘要"的
//     顺序和 AcroForm/SigFlags 这些细节处理对了，自己重写一遍只会更脆；
//   * 密码学（读 .pfx、生成 detached PKCS#7、校验摘要）由 OpenSSL 完成，
//     通过 pdf_pkcs7_signer / pdf_pkcs7_verifier 两张回调表接进 MuPDF。
// 这样既不依赖 MuPDF 编译时带 OpenSSL 支持（vcpkg 的包默认没带），
// 也不用做字节级的 PDF 手术。
// ===========================================================================
#if defined(JIANXPDF_HAVE_OPENSSL)

namespace {

// /Contents 的预留空间。1024 字节只够 RSA-2048 + 一张证书；这里给 8KB，
// 装得下 4096 位密钥和两三级中间证书。真不够时 create_digest 会明确报错，
// 不会悄悄截断（截断 = 产出一个验不过的签名）。
constexpr size_t kSignatureReserve = 8192;

void sslErrorText(char* out, size_t n) {
    if (out == nullptr || n == 0) return;
    out[0] = '\0';
    const unsigned long err = ERR_get_error();
    if (err != 0) ERR_error_string_n(err, out, n);
}

std::string x509NameField(X509_NAME* name, int nid) {
    if (name == nullptr) return std::string();
    const int idx = X509_NAME_get_index_by_NID(name, nid, -1);
    if (idx < 0) return std::string();
    ASN1_STRING* data = X509_NAME_ENTRY_get_data(X509_NAME_get_entry(name, idx));
    if (data == nullptr) return std::string();
    unsigned char* utf8 = nullptr;
    const int len = ASN1_STRING_to_UTF8(&utf8, data);
    std::string out;
    if (len > 0 && utf8 != nullptr) out.assign(reinterpret_cast<char*>(utf8), std::size_t(len));
    OPENSSL_free(utf8);
    return out;
}

// XN_FLAG_RFC2253 会把非 ASCII 字节打成 "\E5\BC\A0" 这种十六进制转义，
// 中文名字在界面上就成了乱码。这里把 \XX 还原成原始字节（其余反斜杠转义原样保留），
// 还原后整串又是合法 UTF-8，PNG/控件直接能显示。
std::string unescapeDnHex(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 2 < text.size() &&
            std::isxdigit(static_cast<unsigned char>(text[i + 1])) != 0 &&
            std::isxdigit(static_cast<unsigned char>(text[i + 2])) != 0) {
            const int hi = std::isdigit(static_cast<unsigned char>(text[i + 1]))
                               ? text[i + 1] - '0'
                               : std::tolower(static_cast<unsigned char>(text[i + 1])) - 'a' + 10;
            const int lo = std::isdigit(static_cast<unsigned char>(text[i + 2]))
                               ? text[i + 2] - '0'
                               : std::tolower(static_cast<unsigned char>(text[i + 2])) - 'a' + 10;
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::string x509NameText(X509_NAME* name) {
    if (name == nullptr) return std::string();
    BIO* bio = BIO_new(BIO_s_mem());
    if (bio == nullptr) return std::string();
    std::string out;
    if (X509_NAME_print_ex(bio, name, 0, XN_FLAG_RFC2253) >= 0) {
        char* p = nullptr;
        const long n = BIO_get_mem_data(bio, &p);
        if (n > 0 && p != nullptr) out = unescapeDnHex(std::string(p, std::size_t(n)));
    }
    BIO_free(bio);
    return out;
}

std::string asn1TimeText(const ASN1_TIME* t) {
    if (t == nullptr) return std::string();
    struct tm tmValue {};
    if (ASN1_TIME_to_tm(t, &tmValue) != 1) return std::string();
    char buf[64] = {0};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d UTC",
                  tmValue.tm_year + 1900, tmValue.tm_mon + 1, tmValue.tm_mday,
                  tmValue.tm_hour, tmValue.tm_min, tmValue.tm_sec);
    return std::string(buf);
}

std::string asn1IntegerText(const ASN1_INTEGER* v) {
    if (v == nullptr) return std::string();
    BIO* bio = BIO_new(BIO_s_mem());
    if (bio == nullptr) return std::string();
    std::string out;
    if (i2a_ASN1_INTEGER(bio, const_cast<ASN1_INTEGER*>(v)) > 0) {
        char* p = nullptr;
        const long n = BIO_get_mem_data(bio, &p);
        if (n > 0 && p != nullptr) {
            out.assign(p, std::size_t(n));
            for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
    }
    BIO_free(bio);
    return out;
}

void fillCertificateInfo(X509* cert, CertificateInfo* info) {
    if (cert == nullptr || info == nullptr) return;
    X509_NAME* subject = X509_get_subject_name(cert);
    X509_NAME* issuer = X509_get_issuer_name(cert);
    info->subject = x509NameText(subject);
    info->issuer = x509NameText(issuer);
    info->commonName = x509NameField(subject, NID_commonName);
    info->organization = x509NameField(subject, NID_organizationName);
    info->email = x509NameField(subject, NID_pkcs9_emailAddress);
    info->serial = asn1IntegerText(X509_get0_serialNumber(cert));
    info->notBefore = asn1TimeText(X509_get0_notBefore(cert));
    info->notAfter = asn1TimeText(X509_get0_notAfter(cert));
    EVP_PKEY* pub = X509_get0_pubkey(cert);
    info->keyBits = (pub != nullptr) ? EVP_PKEY_bits(pub) : 0;
    info->selfSigned = (X509_NAME_cmp(subject, issuer) == 0);
    const bool notYetValid = X509_cmp_current_time(X509_get0_notBefore(cert)) > 0;
    const bool alreadyExpired = X509_cmp_current_time(X509_get0_notAfter(cert)) < 0;
    info->expired = notYetValid || alreadyExpired;
}

// 从一个 detached PKCS#7 里取出签名人证书的信息（用于 /Contents 的展示）
// 从 CMS 里挑出签名者证书。
// 注意不要用 CMS_get0_signers：签名者标识若是 subjectKeyIdentifier（而不是
// issuerAndSerialNumber），那个函数匹配不到证书，会返回空栈。这里改成
// "谁不是别人证书的签发者，谁就是叶子"，没有链时取第一张。
X509* selectLeafCert(STACK_OF(X509)* certs) {
    const int n = (certs != nullptr) ? sk_X509_num(certs) : 0;
    if (n <= 0) return nullptr;
    for (int i = 0; i < n; ++i) {
        X509* c = sk_X509_value(certs, i);
        bool issuerOfOther = false;
        for (int j = 0; j < n && !issuerOfOther; ++j) {
            if (i == j) continue;
            if (X509_check_issued(c, sk_X509_value(certs, j)) == X509_V_OK) issuerOfOther = true;
        }
        if (!issuerOfOther) return c;
    }
    return sk_X509_value(certs, 0);
}

bool readCmsSigner(const unsigned char* der, size_t len, CertificateInfo* info) {
    if (der == nullptr || len == 0 || info == nullptr) return false;
    const unsigned char* p = der;
    CMS_ContentInfo* cms = d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(len));
    if (cms == nullptr) return false;
    bool ok = false;
    STACK_OF(X509)* certs = CMS_get1_certs(cms);
    X509* leaf = selectLeafCert(certs);
    if (leaf != nullptr) {
        fillCertificateInfo(leaf, info);
        ok = true;
    }
    if (certs != nullptr) sk_X509_pop_free(certs, X509_free);
    CMS_ContentInfo_free(cms);
    return ok;
}

bool loadPfxFile(const fs::path& path, const std::string& password, EVP_PKEY** key,
                 X509** cert, STACK_OF(X509)** chain, std::string* why) {
    // 不用 fopen + d2i_PKCS12_fp：Windows 上那套 FILE* BIO 要求宿主导出
    // OPENSSL_Applink，否则运行期直接报 "no OPENSSL_Applink"。自己读进内存更稳。
    std::vector<unsigned char> data;
    {
        std::ifstream in;
#ifdef _WIN32
        in.open(fsPathLong(path).wstring().c_str(), std::ios::binary);
#else
        in.open(fsUtf8(path).c_str(), std::ios::binary);
#endif
        if (!in) {
            *why = pw::i18n::t("证书文件打不开: ") + fsUtf8(path);
            return false;
        }
        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        if (size <= 0) {
            *why = pw::i18n::t("证书文件是空的: ") + fsUtf8(path);
            return false;
        }
        in.seekg(0, std::ios::beg);
        data.resize(static_cast<std::size_t>(size));
        in.read(reinterpret_cast<char*>(data.data()), size);
        if (!in) {
            *why = pw::i18n::t("读取证书文件失败: ") + fsUtf8(path);
            return false;
        }
    }

    const unsigned char* p = data.data();
    PKCS12* p12 = d2i_PKCS12(nullptr, &p, static_cast<long>(data.size()));
    if (p12 == nullptr) {
        *why = pw::i18n::t("不是有效的 PKCS#12 证书文件（扩展名应为 .pfx / .p12）");
        return false;
    }
    const int ok = PKCS12_parse(p12, password.empty() ? nullptr : password.c_str(),
                                key, cert, chain);
    PKCS12_free(p12);
    if (ok != 1 || *key == nullptr || *cert == nullptr) {
        if (*key != nullptr) {
            EVP_PKEY_free(*key);
            *key = nullptr;
        }
        if (*cert != nullptr) {
            X509_free(*cert);
            *cert = nullptr;
        }
        if (*chain != nullptr) {
            sk_X509_pop_free(*chain, X509_free);
            *chain = nullptr;
        }
        *why = pw::i18n::t("证书打不开：密码错误，或文件里没有私钥");
        return false;
    }
    return true;
}

// ---- 证书与 CMS -----------------------------------------------------------

struct PwCredentials {
    EVP_PKEY* key = nullptr;
    X509* cert = nullptr;
    STACK_OF(X509)* chain = nullptr;
    std::string cn, org, orgUnit, email, country;
};

void freeCredentials(PwCredentials* cred) {
    if (cred == nullptr) return;
    if (cred->key != nullptr) EVP_PKEY_free(cred->key);
    if (cred->cert != nullptr) X509_free(cred->cert);
    if (cred->chain != nullptr) sk_X509_pop_free(cred->chain, X509_free);
    cred->key = nullptr;
    cred->cert = nullptr;
    cred->chain = nullptr;
}

char* dupOrNull(fz_context* ctx, const std::string& s) {
    return s.empty() ? nullptr : fz_strdup(ctx, s.c_str());
}

// data = ByteRange 覆盖到的字节（两段已拼接）。返回 detached PKCS#7 的 DER。
bool cmsDetachedSign(PwCredentials& cred, const unsigned char* data, size_t len,
                     std::vector<unsigned char>* der, std::string* why) {
    BIO* bio = BIO_new_mem_buf(data, static_cast<int>(len));
    if (bio == nullptr) {
        *why = pw::i18n::t("OpenSSL 内存分配失败");
        return false;
    }
    CMS_ContentInfo* cms = CMS_sign(cred.cert, cred.key, cred.chain, bio,
                                    CMS_DETACHED | CMS_BINARY | CMS_NOSMIMECAP);
    BIO_free(bio);
    if (cms == nullptr) {
        char err[256] = {0};
        sslErrorText(err, sizeof(err));
        *why = std::string(pw::i18n::t("生成 PKCS#7 签名失败: ")) + err;
        return false;
    }
    unsigned char* out = nullptr;
    const int len2 = i2d_CMS_ContentInfo(cms, &out);
    CMS_ContentInfo_free(cms);
    if (len2 <= 0 || out == nullptr) {
        *why = pw::i18n::t("PKCS#7 编码失败");
        OPENSSL_free(out);
        return false;
    }
    der->assign(out, out + len2);
    OPENSSL_free(out);
    return true;
}

int hexValue(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 在文件里定位 "N 0 obj ... endobj"，限定搜索范围，避免撞上别的对象里的字符串。
bool findObjectSpan(const std::vector<unsigned char>& file, int objNum, size_t* begin,
                    size_t* end) {
    const std::string head = "\n" + std::to_string(objNum) + " 0 obj";
    const std::string text(file.begin(), file.end());
    size_t pos = text.find(head);
    while (pos != std::string::npos) {
        const size_t body = pos + head.size();
        const size_t tail = text.find("endobj", body);
        if (tail != std::string::npos) {
            *begin = pos;
            *end = tail + 6;
            return true;
        }
        pos = text.find(head, pos + 1);
    }
    return false;
}

// 把 /ByteRange 和 /Contents 填成真实值，再算签名。
//
// 为什么不用 MuPDF 自带的 pdf_sign_signature：它在保存时会把待签对象挂到一个
// 手里没有 end_ofs 的 xref 段上，回填时 xref->end_ofs 是未初始化的值，
// 末尾长度会算成天文数字（实测 1.4e14），产出的 /ByteRange 直接越界。
// 这里改成"先让 MuPDF 老老实实写文件，再按字节偏移自己回填"，逻辑少、可验证。
bool sealSignatureObject(const fs::path& filePath, int objNum, PwCredentials& cred,
                         std::string* why) {
    std::vector<unsigned char> file;
    {
        std::ifstream in;
#ifdef _WIN32
        in.open(fsPathLong(filePath).wstring().c_str(), std::ios::binary);
#else
        in.open(fsUtf8(filePath).c_str(), std::ios::binary);
#endif
        if (!in) {
            *why = pw::i18n::t("签名后重新打开文件失败");
            return false;
        }
        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        in.seekg(0, std::ios::beg);
        file.resize(static_cast<std::size_t>(size));
        in.read(reinterpret_cast<char*>(file.data()), size);
    }

    size_t objBegin = 0;
    size_t objEnd = 0;
    if (!findObjectSpan(file, objNum, &objBegin, &objEnd)) {
        *why = pw::i18n::t("在输出文件里找不到签名值对象");
        return false;
    }

    const std::string text(file.begin(), file.end());
    const size_t contentsKey = text.find("/Contents", objBegin);
    if (contentsKey == std::string::npos || contentsKey > objEnd) {
        *why = pw::i18n::t("签名值对象里没有 /Contents");
        return false;
    }
    size_t lt = text.find('<', contentsKey);
    if (lt == std::string::npos || lt > objEnd) {
        *why = pw::i18n::t("/Contents 不是十六进制字符串");
        return false;
    }
    size_t gt = lt + 1;
    while (gt < objEnd && hexValue(static_cast<unsigned char>(text[gt])) >= 0) ++gt;
    if (gt >= objEnd || text[gt] != '>') {
        *why = pw::i18n::t("/Contents 十六进制串没有闭合");
        return false;
    }
    const size_t hexLen = gt - (lt + 1);
    if (hexLen < 64) {
        *why = pw::i18n::t("/Contents 预留空间太小");
        return false;
    }

    // /ByteRange 在 /Contents 前面；解析出四个整数的数字区间，之后按原宽度覆盖
    const size_t brKey = text.rfind("/ByteRange", contentsKey);
    if (brKey == std::string::npos) {
        *why = pw::i18n::t("签名值对象里没有 /ByteRange");
        return false;
    }
    const size_t lb = text.find('[', brKey);
    if (lb == std::string::npos || lb > contentsKey) {
        *why = pw::i18n::t("/ByteRange 格式不正确");
        return false;
    }
    struct NumberSpan {
        size_t begin = 0;
        size_t end = 0;
        long long value = 0;
    };
    NumberSpan numbers[4];
    int found = 0;
    size_t p = lb + 1;
    while (found < 4 && p < contentsKey) {
        while (p < contentsKey && (text[p] == ' ' || text[p] == '\r' || text[p] == '\n')) ++p;
        if (p >= contentsKey || text[p] == ']') break;
        const size_t start = p;
        while (p < contentsKey && text[p] >= '0' && text[p] <= '9') ++p;
        if (p == start) break;
        numbers[found].begin = start;
        numbers[found].end = p;
        numbers[found].value = std::stoll(text.substr(start, p - start));
        ++found;
    }
    if (found != 4) {
        *why = pw::i18n::t("/ByteRange 不是四个整数");
        return false;
    }

    // 覆盖范围：`<` 之前 + `>` 之后（与 MuPDF、Acrobat 的口径一致）
    const size_t fileSize = file.size();
    const size_t secondStart = gt + 1;
    if (lt > fileSize || secondStart > fileSize) {
        *why = pw::i18n::t("/Contents 位置异常");
        return false;
    }

    // 1) 先填 /ByteRange（十进制，前面补 0 保持长度不变）。
    //    必须比算摘要更早：摘要要盖住"最终写进文件的字节"，包括这四个数字。
    const long long values[4] = {0, static_cast<long long>(lt), static_cast<long long>(secondStart),
                                 static_cast<long long>(fileSize - secondStart)};
    for (int i = 0; i < 4; ++i) {
        std::string digits = std::to_string(values[i]);
        const size_t width = numbers[i].end - numbers[i].begin;
        if (digits.size() > width) {
            *why = pw::i18n::t("文件太大，/ByteRange 预留位数不够");
            return false;
        }
        digits.insert(0, width - digits.size(), '0');
        for (size_t k = 0; k < width; ++k) {
            file[numbers[i].begin + k] = static_cast<unsigned char>(digits[k]);
        }
    }

    // 2) 取被覆盖的两段字节，生成签名
    std::vector<unsigned char> covered;
    covered.reserve(lt + (fileSize - secondStart));
    covered.insert(covered.end(), file.begin(), file.begin() + static_cast<std::ptrdiff_t>(lt));
    covered.insert(covered.end(), file.begin() + static_cast<std::ptrdiff_t>(secondStart), file.end());

    std::vector<unsigned char> der;
    if (!cmsDetachedSign(cred, covered.data(), covered.size(), &der, why)) return false;
    if (der.size() * 2 > hexLen) {
        *why = pw::i18n::t("签名体积超出 /Contents 预留空间（证书链太长）");
        return false;
    }

    // 3) 填 /Contents：DER 转十六进制，剩下补 0
    static const char* kHex = "0123456789ABCDEF";
    for (size_t i = 0; i < hexLen; ++i) {
        const std::size_t byteIndex = i / 2;
        unsigned char v = 0;
        if (byteIndex < der.size()) {
            v = (i % 2 == 0) ? static_cast<unsigned char>((der[byteIndex] >> 4) & 0x0F)
                             : static_cast<unsigned char>(der[byteIndex] & 0x0F);
        }
        file[lt + 1 + i] = static_cast<unsigned char>(kHex[v]);
    }

    // 3) 整体写回（长度没变，前面写过的偏移依旧成立）
    std::ofstream out;
#ifdef _WIN32
    out.open(fsPathLong(filePath).wstring().c_str(), std::ios::binary | std::ios::trunc);
#else
    out.open(fsUtf8(filePath).c_str(), std::ios::binary | std::ios::trunc);
#endif
    if (!out) {
        *why = pw::i18n::t("写回签名文件失败");
        return false;
    }
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    if (!out.good()) {
        *why = pw::i18n::t("写回签名文件失败");
        return false;
    }
    return true;
}

// ---- MuPDF 的 verifier 回调 ----------------------------------------------

struct PwVerifier {
    pdf_pkcs7_verifier base {};
    int refs = 1;
};

PwVerifier* asVerifier(pdf_pkcs7_verifier* verifier) {
    return reinterpret_cast<PwVerifier*>(verifier);
}

void verifierDrop(fz_context*, pdf_pkcs7_verifier* verifier) {
    PwVerifier* self = asVerifier(verifier);
    if (--self->refs > 0) return;
    delete self;
}

// 证书链是否受信：用 OpenSSL 的默认信任库（系统 CA 目录）走一遍 X509_verify_cert。
// 自签证书（自己用 openssl 生成的那种）会明确返回 SELF_SIGNED，
// 界面就能把"签名有效但证书不受信"和"文件被改过"分开说。
pdf_signature_error verifierCheckCertificate(fz_context*, pdf_pkcs7_verifier*,
                                             unsigned char* sig, size_t len) {
    const unsigned char* p = sig;
    CMS_ContentInfo* cms = d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(len));
    if (cms == nullptr) return PDF_SIGNATURE_ERROR_UNKNOWN;

    pdf_signature_error result = PDF_SIGNATURE_ERROR_NO_CERTIFICATE;
    STACK_OF(X509)* all = CMS_get1_certs(cms);
    X509* leaf = selectLeafCert(all);
    if (leaf != nullptr) {
        X509_STORE* store = X509_STORE_new();
        X509_STORE_CTX* vctx = X509_STORE_CTX_new();
        if (store != nullptr && vctx != nullptr) {
            X509_STORE_set_default_paths(store);
            if (X509_STORE_CTX_init(vctx, store, leaf, all) == 1) {
                if (X509_verify_cert(vctx) == 1) {
                    result = PDF_SIGNATURE_ERROR_OKAY;
                } else {
                    const int err = X509_STORE_CTX_get_error(vctx);
                    if (err == X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT) {
                        result = PDF_SIGNATURE_ERROR_SELF_SIGNED;
                    } else if (err == X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN) {
                        result = PDF_SIGNATURE_ERROR_SELF_SIGNED_IN_CHAIN;
                    } else {
                        result = PDF_SIGNATURE_ERROR_NOT_TRUSTED;
                    }
                }
            }
        }
        if (vctx != nullptr) X509_STORE_CTX_free(vctx);
        if (store != nullptr) X509_STORE_free(store);
    }
    if (all != nullptr) sk_X509_pop_free(all, X509_free);
    CMS_ContentInfo_free(cms);
    return result;
}

pdf_signature_error verifierCheckDigest(fz_context* ctx, pdf_pkcs7_verifier*,
                                        fz_stream* in, unsigned char* sig, size_t len) {
    fz_buffer* buf = nullptr;
    BIO* bio = nullptr;
    BIO* sink = nullptr;
    CMS_ContentInfo* cms = nullptr;
    X509_STORE* store = nullptr;
    pdf_signature_error result = PDF_SIGNATURE_ERROR_DIGEST_FAILURE;

    fz_var(buf);
    fz_var(bio);
    fz_var(sink);
    fz_var(cms);
    fz_var(store);

    fz_try(ctx) {
        buf = fz_read_all(ctx, in, 0);
        unsigned char* data = nullptr;
        const size_t dataLen = fz_buffer_storage(ctx, buf, &data);
        bio = BIO_new_mem_buf(data, static_cast<int>(dataLen));
        const unsigned char* p = sig;
        cms = d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(len));
        if (bio != nullptr && cms != nullptr) {
            sink = BIO_new(BIO_s_null());
            store = X509_STORE_new();
            if (CMS_verify(cms, nullptr, store, bio, sink,
                           CMS_BINARY | CMS_NO_SIGNER_CERT_VERIFY) == 1) {
                result = PDF_SIGNATURE_ERROR_OKAY;
            }
        }
    }
    fz_always(ctx) {
        X509_STORE_free(store);
        CMS_ContentInfo_free(cms);
        BIO_free(sink);
        BIO_free(bio);
        fz_drop_buffer(ctx, buf);
    }
    fz_catch(ctx) { result = PDF_SIGNATURE_ERROR_DIGEST_FAILURE; }
    return result;
}

pdf_pkcs7_distinguished_name* verifierSignatory(fz_context* ctx, pdf_pkcs7_verifier*,
                                                unsigned char* sig, size_t len) {
    const unsigned char* p = sig;
    CMS_ContentInfo* cms = d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(len));
    if (cms == nullptr) return nullptr;

    pdf_pkcs7_distinguished_name* dn = nullptr;
    STACK_OF(X509)* certs = CMS_get1_certs(cms);
    X509* leaf = selectLeafCert(certs);
    if (leaf != nullptr) {
        X509_NAME* subject = X509_get_subject_name(leaf);
        dn = static_cast<pdf_pkcs7_distinguished_name*>(
            fz_calloc(ctx, 1, sizeof(pdf_pkcs7_distinguished_name)));
        dn->cn = dupOrNull(ctx, x509NameField(subject, NID_commonName));
        dn->o = dupOrNull(ctx, x509NameField(subject, NID_organizationName));
        dn->ou = dupOrNull(ctx, x509NameField(subject, NID_organizationalUnitName));
        dn->email = dupOrNull(ctx, x509NameField(subject, NID_pkcs9_emailAddress));
        dn->c = dupOrNull(ctx, x509NameField(subject, NID_countryName));
    }
    if (certs != nullptr) sk_X509_pop_free(certs, X509_free);
    CMS_ContentInfo_free(cms);
    return dn;
}

// ---- 签名外观 ------------------------------------------------------------

std::string truncateUtf8(const std::string& text, size_t maxChars) {
    std::vector<std::uint32_t> cps = utf8Codepoints(text);
    if (cps.size() <= maxChars) return text;
    std::string out;
    for (size_t i = 0; i + 1 < maxChars; ++i) {
        const std::uint32_t cp = cps[i];
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    out += "…";
    return out;
}

// 自己画签名面板：MuPDF 自带的默认外观用的是 Base-14 Helvetica，
// 中文签字名会变成空白/问号。这里沿用 OCR 文字层那套"非嵌入 UTF16 CJK 字体"，
// 体积零增量（不嵌字体程序），中文名、原因、位置都能正常显示。
bool setSignatureAppearance(fz_context* ctx, pdf_document* doc, pdf_annot* widget,
                            fz_rect rect, const std::string& name, const std::string& when,
                            const std::string& reason, const std::string& location) {
    const float w = rect.x1 - rect.x0;
    const float h = rect.y1 - rect.y0;
    if (w < 24.0f || h < 14.0f) return false;

    fz_font* font = nullptr;
    fz_try(ctx) { font = fz_new_cjk_font(ctx, FZ_ADOBE_GB); }
    fz_catch(ctx) { font = nullptr; }
    if (font == nullptr) return false;

    pdf_obj* fontRef = nullptr;
    fz_try(ctx) { fontRef = pdf_add_cjk_font(ctx, doc, font, FZ_ADOBE_GB, 0, 0); }
    fz_catch(ctx) { fontRef = nullptr; }
    if (fontRef == nullptr) {
        fz_drop_font(ctx, font);
        return false;
    }

    const float baseSize = std::max(6.0f, std::min(8.5f, h / 7.5f));
    std::string ops;
    char head[160] = {0};
    std::snprintf(head, sizeof(head),
                  "q 1 1 1 rg 0 0 %.2f %.2f re f 0.55 0.55 0.55 RG 0.7 w "
                  "0.45 0.45 %.2f %.2f re S Q\n",
                  w, h, w - 0.9f, h - 0.9f);
    ops += head;

    auto drawLine = [&ops](float y, float size, const char* fontKey, const std::string& text) {
        if (text.empty()) return;
        char lead[128] = {0};
        std::snprintf(lead, sizeof(lead), "BT /%s %.2f Tf 0 g 1 0 0 1 5.00 %.2f Tm <", fontKey,
                      size, y);
        ops += lead;
        ops += utf16HexOf(text);
        ops += "> Tj ET\n";
    };

    // 首行：签字人；随后依次是时间、原因、位置，放不下就截断（外观只是给人看的）。
    float y = h - baseSize - 4.0f;
    drawLine(y, baseSize + 0.6f, "PwSig", truncateUtf8(name, 22));
    y -= baseSize + 2.6f;
    if (y > 2.0f) drawLine(y, baseSize, "PwSig", when);
    if (!reason.empty()) {
        y -= baseSize + 2.0f;
        if (y > 2.0f) drawLine(y, baseSize, "PwSig", truncateUtf8(reason, 26));
    }
    if (!location.empty()) {
        y -= baseSize + 2.0f;
        if (y > 2.0f) drawLine(y, baseSize, "PwSig", truncateUtf8(location, 18));
    }

    pdf_obj* resources = pdf_new_dict(ctx, doc, 1);
    pdf_obj* fonts = pdf_new_dict(ctx, doc, 1);
    pdf_dict_puts(ctx, fonts, "PwSig", fontRef);
    pdf_dict_put_drop(ctx, resources, PDF_NAME(Font), fonts);

    fz_buffer* contents = fz_new_buffer_from_copied_data(
        ctx, reinterpret_cast<const unsigned char*>(ops.data()), ops.size());
    const fz_rect bbox = fz_make_rect(0, 0, w, h);
    pdf_set_annot_appearance(ctx, widget, "N", nullptr, fz_identity, bbox, resources, contents);

    fz_drop_buffer(ctx, contents);
    pdf_drop_obj(ctx, resources);
    fz_drop_font(ctx, font);
    return true;
}

void putTextKey(fz_context* ctx, pdf_obj* dict, pdf_obj* key, const std::string& value) {
    if (!value.empty()) pdf_dict_put_text_string(ctx, dict, key, value.c_str());
}

// 增量写盘：先保证 output 已存在原始字节（MuPDF 的增量写会把 doc 的原始内容
// 拷贝过来），再把新对象 + 新 xref 追加在后面。旧签名覆盖的字节因此一个都没变。
void writeSignedDocument(fz_context* ctx, pdf_document* doc, const fs::path& output,
                         bool incremental) {
    pdf_write_options opts = pdf_default_write_options;
    opts.do_incremental = incremental ? 1 : 0;
    // 签名对象必须是一个独立、未压缩的顶层对象：MuPDF 回填摘要时要按字节偏移
    // 找 /ByteRange、/Contents、/Filter 这三段，塞进 ObjStm 里就找不到了。
    opts.do_use_objstms = 0;
    opts.do_garbage = 0;
    opts.do_compress = 0;
    opts.do_encrypt = PDF_ENCRYPT_KEEP;
#ifdef _WIN32
    savePdfDocU8(ctx, doc, output, &opts, L"w+b");
#else
    pdf_save_document(ctx, doc, fsUtf8(output).c_str(), &opts);
#endif
}

// PDF 日期 "D:YYYYMMDDHHmmSS+08'00'" → "YYYY-MM-DD HH:MM:SS"
std::string formatPdfDate(const std::string& raw) {
    std::string digits;
    for (const char c : raw) {
        if (c >= '0' && c <= '9') digits.push_back(c);
    }
    if (digits.size() < 8) return raw;
    std::string out = digits.substr(0, 4) + "-" + digits.substr(4, 2) + "-" + digits.substr(6, 2);
    if (digits.size() >= 14) {
        out += " " + digits.substr(8, 2) + ":" + digits.substr(10, 2) + ":" + digits.substr(12, 2);
    }
    return out;
}

// 读一个签名域 / 控件的全部信息并当场校验。校验失败不抛异常，写进 issue 里。
SignatureInfo readSignature(fz_context* ctx, PwVerifier* verifier, pdf_annot* widget,
                            int pageNo, long long fileSize) {
    SignatureInfo info;
    info.page = pageNo;

    pdf_obj* obj = pdf_annot_obj(ctx, widget);
    const char* field = pdf_dict_get_text_string_opt(ctx, obj, PDF_NAME(T));
    if (field != nullptr) info.fieldName = field;

    pdf_obj* v = pdf_dict_get(ctx, obj, PDF_NAME(V));
    if (!pdf_is_dict(ctx, v)) return info;                 // 空签名域：还没签
    if (pdf_dict_get(ctx, v, PDF_NAME(ByteRange)) == nullptr) return info;
    info.hasSignature = true;

    const char* name = pdf_dict_get_text_string_opt(ctx, v, PDF_NAME(Name));
    const char* reason = pdf_dict_get_text_string_opt(ctx, v, PDF_NAME(Reason));
    const char* location = pdf_dict_get_text_string_opt(ctx, v, PDF_NAME(Location));
    const char* when = pdf_dict_get_text_string_opt(ctx, v, PDF_NAME(M));
    if (name != nullptr) info.signerName = name;
    if (reason != nullptr) info.reason = reason;
    if (location != nullptr) info.location = location;
    if (when != nullptr) info.signedAt = formatPdfDate(when);

    fz_try(ctx) {
        const pdf_signature_error digestErr = pdf_check_widget_digest(ctx, &verifier->base, widget);
        info.digestOk = (digestErr == PDF_SIGNATURE_ERROR_OKAY);
        if (!info.digestOk) {
            const char* desc = pdf_signature_error_description(digestErr);
            info.issue = desc != nullptr ? desc : pw::i18n::t("摘要校验失败");
        }
        const pdf_signature_error certErr =
            pdf_check_widget_certificate(ctx, &verifier->base, widget);
        info.certificateTrusted = (certErr == PDF_SIGNATURE_ERROR_OKAY);
        info.selfSigned = (certErr == PDF_SIGNATURE_ERROR_SELF_SIGNED ||
                           certErr == PDF_SIGNATURE_ERROR_SELF_SIGNED_IN_CHAIN);
        if (!info.certificateTrusted && !info.selfSigned && info.issue.empty()) {
            const char* desc = pdf_signature_error_description(certErr);
            info.issue = desc != nullptr ? desc : pw::i18n::t("证书不受信任");
        }
    }
    fz_catch(ctx) {
        info.issue = fz_caught_message(ctx);
    }

    fz_try(ctx) {
        pdf_pkcs7_distinguished_name* dn =
            pdf_signature_get_widget_signatory(ctx, &verifier->base, widget);
        if (dn != nullptr) {
            if (info.signerName.empty() && dn->cn != nullptr) info.signerName = dn->cn;
            char* full = pdf_signature_format_distinguished_name(ctx, dn);
            if (full != nullptr) {
                info.distinguishedName = full;
                fz_free(ctx, full);
            }
            pdf_signature_drop_distinguished_name(ctx, dn);
        }
    }
    fz_catch(ctx) { fz_rethrow(ctx); }

    // 证书细节（颁发者/序列号/有效期）直接从 /Contents 里的 CMS 取，
    // 不依赖 verifier 回调里拿不到的字段。
    size_t contentsLen = 0;
    const char* contents = pdf_dict_get_string(ctx, v, PDF_NAME(Contents), &contentsLen);
    if (contents != nullptr && contentsLen > 0) {
        CertificateInfo ci;
        if (readCmsSigner(reinterpret_cast<const unsigned char*>(contents), contentsLen, &ci)) {
            info.issuer = ci.issuer;
            info.serial = ci.serial;
            info.certNotAfter = ci.notAfter;
            info.selfSigned = info.selfSigned || ci.selfSigned;
            if (info.signerName.empty()) info.signerName = ci.commonName;
            if (ci.expired && info.issue.empty()) info.issue = pw::i18n::t("签名证书已过期");
        }
    }

    pdf_obj* byteRange = pdf_dict_get(ctx, v, PDF_NAME(ByteRange));
    if (pdf_is_array(ctx, byteRange) && fileSize > 0) {
        // /ByteRange = [off1 len1 off2 len2 ...]，最后一段的 起点+长度 必须刚好到文件末尾
        const int n = pdf_array_len(ctx, byteRange);
        if (n >= 4 && (n % 2) == 0) {
            const long long start2 = pdf_to_int64(ctx, pdf_array_get(ctx, byteRange, n - 2));
            const long long len2 = pdf_to_int64(ctx, pdf_array_get(ctx, byteRange, n - 1));
            info.coversWholeDocument = (start2 >= 0 && len2 >= 0 && start2 + len2 >= fileSize);
        }
    }
    return info;
}

}  // namespace

bool signatureAvailable(std::string* why) {
    if (why != nullptr) why->clear();
    return true;
}

Result<CertificateInfo> readCertificate(const fs::path& pfxPath, const std::string& password) {
    if (pfxPath.empty()) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("没有指定证书文件"));
    }
    if (!existsLong(pfxPath)) {
        return Status::error(ErrorCode::InvalidArgument,
                             pw::i18n::t("证书文件不存在: ") + fsUtf8(pfxPath));
    }
    EVP_PKEY* key = nullptr;
    X509* cert = nullptr;
    STACK_OF(X509)* chain = nullptr;
    std::string why;
    if (!loadPfxFile(pfxPath, password, &key, &cert, &chain, &why)) {
        return Status::error(ErrorCode::InvalidArgument, why);
    }
    CertificateInfo info;
    fillCertificateInfo(cert, &info);
    EVP_PKEY_free(key);
    X509_free(cert);
    if (chain != nullptr) sk_X509_pop_free(chain, X509_free);
    return info;
}

Status signPdf(const fs::path& input, const fs::path& output, const SignRequest& request) {
    std::string why;
    if (!signatureAvailable(&why)) return Status::error(ErrorCode::BackendMissing, why);
    if (input.empty() || output.empty()) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入或输出路径为空"));
    }
    if (!existsLong(input)) {
        return Status::error(ErrorCode::IoError, pw::i18n::t("文件不存在: ") + fsUtf8(input));
    }
    if (!existsLong(request.pfxPath)) {
        return Status::error(ErrorCode::InvalidArgument,
                             pw::i18n::t("证书文件不存在: ") + fsUtf8(request.pfxPath));
    }
    {
        std::error_code ec;
        if (fs::exists(output, ec)) {
            std::error_code sameEc;
            if (fs::equivalent(input, output, sameEc) && !sameEc) {
                return Status::error(ErrorCode::InvalidArgument,
                                     pw::i18n::t("输出不能覆盖源文件，请另存为"));
            }
        }
    }

    EVP_PKEY* key = nullptr;
    X509* cert = nullptr;
    STACK_OF(X509)* chain = nullptr;
    std::string certWhy;
    if (!loadPfxFile(request.pfxPath, request.pfxPassword, &key, &cert, &chain, &certWhy)) {
        return Status::error(ErrorCode::InvalidArgument, certWhy);
    }

    PwCredentials credentials;
    credentials.key = key;
    credentials.cert = cert;
    credentials.chain = chain;
    {
        X509_NAME* subject = X509_get_subject_name(cert);
        credentials.cn = x509NameField(subject, NID_commonName);
        credentials.org = x509NameField(subject, NID_organizationName);
        credentials.orgUnit = x509NameField(subject, NID_organizationalUnitName);
        credentials.email = x509NameField(subject, NID_pkcs9_emailAddress);
        credentials.country = x509NameField(subject, NID_countryName);
    }
    const std::string displayName =
        request.displayName.empty() ? credentials.cn : request.displayName;

    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (ctx == nullptr) {
        freeCredentials(&credentials);
        return Status::error(ErrorCode::Internal, pw::i18n::t("无法创建 MuPDF 上下文"));
    }
    bool registered = false;
    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        registered = true;
    }
    fz_catch(ctx) { registered = false; }
    if (!registered) {
        fz_drop_context(ctx);
        freeCredentials(&credentials);
        return Status::error(ErrorCode::Internal, pw::i18n::t("MuPDF 文档处理器注册失败"));
    }

    pdf_document* doc = nullptr;
    pdf_page* page = nullptr;
    pdf_annot* widget = nullptr;
    bool savedIncrementally = false;
    int sigObjectNum = 0;
    char msg[512] = {0};
    bool failed = false;

    fz_try(ctx) {
        doc = openPdfDocU8(ctx, input);
        if (doc == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "%s", pw::i18n::t("无法打开源 PDF"));

        fz_document* fzdoc = reinterpret_cast<fz_document*>(doc);
        if (fz_needs_password(ctx, fzdoc)) {
            // 加密件的增量写还要处理加密字典和 AES 字符串加密，先明确拒绝，
            // 免得产出一个"看起来签了、其实验不过"的文件。
            fz_throw(ctx, FZ_ERROR_GENERIC, "%s",
                     pw::i18n::t("文档已加密，请先在「加密 / 解密」里去密码再签名"));
        }

        const int pageCount = pdf_count_pages(ctx, doc);
        if (pageCount <= 0) fz_throw(ctx, FZ_ERROR_GENERIC, "%s", pw::i18n::t("文档没有页面"));
        if (request.page < 0 || request.page >= pageCount) {
            fz_throw(ctx, FZ_ERROR_GENERIC, "%s", pw::i18n::t("页码超出范围"));
        }

        // 已有签名必须走增量追加，否则重排整个文件会让旧签名的字节范围失效。
        // 没有签名时走完整重写：MuPDF 1.26 的"增量 + 签名回填"在写盘时
        // 会再切一个 xref 段，/ByteRange 末尾长度会算成负数，产出的签名验不过。
        const bool appendToExisting = pdf_count_signatures(ctx, doc) > 0;
        savedIncrementally = appendToExisting;

        page = pdf_load_page(ctx, doc, request.page);
        if (page == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "%s", pw::i18n::t("读取页面失败"));

        char fieldName[64] = {0};
        pdf_create_field_name(ctx, doc, "Signature", fieldName, sizeof(fieldName));
        widget = pdf_create_signature_widget(ctx, page, fieldName);
        if (widget == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "%s", pw::i18n::t("创建签名域失败"));

        pdf_set_annot_language(ctx, widget,
                               fz_text_language_from_string(
                                   pw::i18n::effective() == pw::i18n::Lang::En ? "en" : "zh-Hans"));

        // 显示空间（左上原点、y 向下）→ 页面用户空间；
        // 位置为 Invisible 时不生成外观（空矩形）。
        fz_rect userRect = fz_empty_rect;
        RectD where = request.rect;
        if (request.placement != SignaturePlacement::Custom &&
            request.placement != SignaturePlacement::Invisible) {
            // 按角放：拿页面显示空间的边界算，页面多大都能贴边
            pdf_obj* pageObj = pdf_lookup_page_obj(ctx, doc, request.page);
            const PageTransform t = pageTransform(ctx, pageObj);
            const double w = std::max(24.0, request.width);
            const double h = std::max(14.0, request.height);
            const double m = std::max(0.0, request.margin);
            const bool right = request.placement == SignaturePlacement::BottomRight ||
                               request.placement == SignaturePlacement::TopRight;
            const bool top = request.placement == SignaturePlacement::TopLeft ||
                             request.placement == SignaturePlacement::TopRight;
            where.x0 = right ? t.dispbox.x1 - m - w : t.dispbox.x0 + m;
            where.y0 = top ? t.dispbox.y0 + m : t.dispbox.y1 - m - h;
            where.x1 = where.x0 + w;
            where.y1 = where.y0 + h;
        }
        if (request.placement != SignaturePlacement::Invisible && !where.empty()) {
            pdf_obj* pageObj = pdf_lookup_page_obj(ctx, doc, request.page);
            const PageTransform transform = pageTransform(ctx, pageObj);
            userRect = rectToUser(transform, where);
            if (userRect.x1 - userRect.x0 < 24.0f || userRect.y1 - userRect.y0 < 14.0f) {
                fz_throw(ctx, FZ_ERROR_GENERIC, "%s", pw::i18n::t("签名区域太小"));
            }
        }
        pdf_set_annot_rect(ctx, widget, userRect);

        // 签名时间：/M 和外观都用本地时间，让签字人和阅读器看到的一致
        char whenText[40] = {0};
        char pdfDate[32] = {0};
        {
            const std::time_t now = std::time(nullptr);
            std::tm localTm {};
#ifdef _WIN32
            localtime_s(&localTm, &now);
#else
            localtime_r(&now, &localTm);
#endif
            std::snprintf(whenText, sizeof(whenText), "%04d-%02d-%02d %02d:%02d",
                          localTm.tm_year + 1900, localTm.tm_mon + 1, localTm.tm_mday,
                          localTm.tm_hour, localTm.tm_min);
            std::snprintf(pdfDate, sizeof(pdfDate), "D:%04d%02d%02d%02d%02d%02d",
                          localTm.tm_year + 1900, localTm.tm_mon + 1, localTm.tm_mday,
                          localTm.tm_hour, localTm.tm_min, localTm.tm_sec);
        }

        // 中文签字名用自绘外观；失败也不影响签名本身（只是没那块面板）
        if (!fz_is_empty_rect(userRect)) {
            fz_try(ctx) {
                setSignatureAppearance(ctx, doc, widget, userRect, displayName, whenText,
                                       request.reason, request.location);
            }
            fz_catch(ctx) { /* 外观是装饰，失败就算了 */ }
        }

        // 签名值字典。/ByteRange 先写四个 10 位的占位数字，落盘后按同样的
        // 位数覆盖成真实偏移：长度不变，才敢在文件里原地改。
        pdf_obj* sigValue = pdf_new_dict(ctx, doc, 10);
        pdf_dict_put(ctx, sigValue, PDF_NAME(Type), PDF_NAME(Sig));
        pdf_dict_put(ctx, sigValue, PDF_NAME(Filter), PDF_NAME(Adobe_PPKLite));
        pdf_dict_put(ctx, sigValue, PDF_NAME(SubFilter), PDF_NAME(adbe_pkcs7_detached));
        putTextKey(ctx, sigValue, PDF_NAME(Name), displayName);
        putTextKey(ctx, sigValue, PDF_NAME(Reason), request.reason);
        putTextKey(ctx, sigValue, PDF_NAME(Location), request.location);
        putTextKey(ctx, sigValue, PDF_NAME(ContactInfo), request.contactInfo);
        pdf_dict_put_text_string(ctx, sigValue, PDF_NAME(M), pdfDate);
        {
            pdf_obj* byteRange = pdf_new_array(ctx, doc, 4);
            for (int i = 0; i < 4; ++i) pdf_array_push_int(ctx, byteRange, 1000000000LL);
            pdf_dict_put_drop(ctx, sigValue, PDF_NAME(ByteRange), byteRange);
            // 8KB 预留：RSA-2048 + 一张证书约 1.2KB，4096 位加中间证书也放得下
            std::vector<unsigned char> reserve(kSignatureReserve, 0);
            pdf_dict_put_drop(ctx, sigValue, PDF_NAME(Contents),
                              pdf_new_string(ctx, reinterpret_cast<const char*>(reserve.data()),
                                             reserve.size()));
        }

        // pdf_new_dict 只是内存里的直接对象，要先登记进 xref 才有对象号；
        // 有了对象号，/V 和 DocMDP 的 /Perms 才能指回它。
        // 用 pdf_add_object（保留我们的引用），后面还要往字典里补 /Reference。
        pdf_obj* sigRef = pdf_add_object(ctx, doc, sigValue);
        const int sigNum = pdf_to_num(ctx, sigRef);
        if (sigNum <= 0) fz_throw(ctx, FZ_ERROR_GENERIC, "%s", pw::i18n::t("创建签名值对象失败"));
        if (sigNum > 0 && request.certify) {
            // 认证签名：P=1 表示签完之后不允许任何改动
            pdf_obj* references = pdf_dict_put_array(ctx, sigValue, PDF_NAME(Reference), 1);
            pdf_obj* ref = pdf_array_push_dict(ctx, references, 4);
            pdf_obj* params = pdf_dict_put_dict(ctx, ref, PDF_NAME(TransformParams), 3);
            pdf_dict_put_int(ctx, params, PDF_NAME(P), 1);
            pdf_dict_put_name(ctx, params, PDF_NAME(V), "1.2");
            pdf_obj* root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
            pdf_obj* perms = pdf_dict_get(ctx, root, PDF_NAME(Perms));
            if (!pdf_is_dict(ctx, perms)) perms = pdf_dict_put_dict(ctx, root, PDF_NAME(Perms), 1);
            pdf_dict_put_drop(ctx, perms, PDF_NAME(DocMDP),
                              pdf_new_indirect(ctx, doc, sigNum, 0));
        }

        // 挂到控件上，并打开 AcroForm /SigFlags（Sigexist|AppendOnly），
        // 阅读器才会把这个域当签名域处理。
        pdf_obj* widgetObj = pdf_annot_obj(ctx, widget);
        pdf_dict_put(ctx, widgetObj, PDF_NAME(V), sigRef);
        {
            pdf_obj* root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
            pdf_obj* form = pdf_dict_get(ctx, root, PDF_NAME(AcroForm));
            if (!pdf_is_dict(ctx, form)) {
                form = pdf_dict_put_dict(ctx, root, PDF_NAME(AcroForm), 1);
            }
            const int sigFlags = pdf_dict_get_int(ctx, form, PDF_NAME(SigFlags));
            pdf_dict_put_int(ctx, form, PDF_NAME(SigFlags), sigFlags | 3);
        }
        sigObjectNum = sigNum;
        pdf_drop_obj(ctx, sigRef);
        pdf_drop_obj(ctx, sigValue);

        writeSignedDocument(ctx, doc, output, savedIncrementally);
    }
    fz_catch(ctx) {
        failed = true;
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
    }

    if (widget != nullptr) pdf_drop_widget(ctx, widget);
    if (page != nullptr) pdf_drop_page(ctx, page);
    if (doc != nullptr) pdf_drop_document(ctx, doc);
    fz_drop_context(ctx);

    // 文件已经落盘，再按真实字节偏移回填 /ByteRange 和 /Contents
    if (!failed && sigObjectNum > 0) {
        std::string sealWhy;
        if (!sealSignatureObject(output, sigObjectNum, credentials, &sealWhy)) {
            failed = true;
            std::snprintf(msg, sizeof(msg), "%s", sealWhy.c_str());
        }
    }
    freeCredentials(&credentials);

    if (failed) {
        // 半个文件比没有更糟：失败就把残留的清掉
        std::error_code ec;
        fs::remove(output, ec);
        return Status::error(ErrorCode::IoError, msg[0] != '\0' ? msg : "sign failed");
    }
    return Status::success();
}

Result<std::vector<SignatureInfo>> verifySignatures(const fs::path& input,
                                                    const std::string& password) {
    std::string why;
    if (!signatureAvailable(&why)) return Status::error(ErrorCode::BackendMissing, why);
    if (input.empty()) {
        return Status::error(ErrorCode::InvalidArgument, pw::i18n::t("输入路径为空"));
    }
    if (!existsLong(input)) {
        return Status::error(ErrorCode::IoError, pw::i18n::t("文件不存在: ") + fsUtf8(input));
    }

    long long fileSize = -1;
    {
        std::error_code ec;
        const auto size = fs::file_size(input, ec);
        if (!ec) fileSize = static_cast<long long>(size);
    }

    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (ctx == nullptr) return Status::error(ErrorCode::Internal, pw::i18n::t("无法创建 MuPDF 上下文"));
    bool registered = false;
    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        registered = true;
    }
    fz_catch(ctx) { registered = false; }
    if (!registered) {
        fz_drop_context(ctx);
        return Status::error(ErrorCode::Internal, pw::i18n::t("MuPDF 文档处理器注册失败"));
    }

    auto* verifier = new PwVerifier();
    verifier->base.drop = verifierDrop;
    verifier->base.check_certificate = verifierCheckCertificate;
    verifier->base.check_digest = verifierCheckDigest;
    verifier->base.get_signatory = verifierSignatory;

    std::vector<SignatureInfo> out;
    pdf_document* doc = nullptr;
    char msg[512] = {0};
    bool failed = false;

    fz_try(ctx) {
        doc = openPdfForEdit(ctx, input, password);
        const int pageCount = pdf_count_pages(ctx, doc);
        for (int i = 0; i < pageCount; ++i) {
            pdf_page* page = pdf_load_page(ctx, doc, i);
            if (page == nullptr) continue;
            pdf_annot* widget = pdf_first_widget(ctx, page);
            while (widget != nullptr) {
                pdf_obj* obj = pdf_annot_obj(ctx, widget);
                if (pdf_dict_get_inheritable(ctx, obj, PDF_NAME(FT)) == PDF_NAME(Sig)) {
                    out.push_back(readSignature(ctx, verifier, widget, i + 1, fileSize));
                }
                widget = pdf_next_widget(ctx, widget);
            }
            pdf_drop_page(ctx, page);
        }
    }
    fz_catch(ctx) {
        failed = true;
        std::snprintf(msg, sizeof(msg), "%s", fz_caught_message(ctx));
    }

    if (doc != nullptr) pdf_drop_document(ctx, doc);
    fz_drop_context(ctx);
    verifierDrop(nullptr, &verifier->base);

    if (failed) return Status::error(ErrorCode::IoError, msg);
    return out;
}

#endif  // JIANXPDF_HAVE_OPENSSL

}  // namespace pw

#endif  // JIANXPDF_HAVE_MUPDF

