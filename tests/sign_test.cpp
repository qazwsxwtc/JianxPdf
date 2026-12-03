// 数字签名端到端测试：现场造证书和 PDF，真签、真验、真改。
//
// 覆盖的关键点：
//   1. 自签证书 + PKCS#12 能读出来（中文 CN 不乱码）；
//   2. 签名后文件变大、签名域出现在页面上、摘要校验通过、覆盖到文件末尾；
//   3. 篡改签名字节范围里的内容 → 摘要校验必须失败（否则"签名"没有意义）；
//   4. 在已签名的文档上再签一次 → 两条签名都有效（增量更新没破坏前一版字节）；
//   5. 认证签名会写 /Perms /DocMDP。
//
// 只在同时有 MuPDF 和 OpenSSL 的构建里编。

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include <openssl/evp.h>
#include <openssl/pkcs12.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "jianxpdf/config.hpp"
#include "jianxpdf/signature.hpp"

namespace fs = std::filesystem;
using namespace pw;

namespace {

int gFailures = 0;

void check(bool cond, const std::string& what) {
    std::cout << (cond ? "  [ok]   " : "  [FAIL] ") << what << "\n";
    if (!cond) ++gFailures;
}

// 一份自签证书（CN=张三）+ 带私钥的 .pfx，模拟用户在 CA 拿到的证书文件。
bool makeTestPfx(const fs::path& pfxPath, const std::string& password, std::string* error) {
    EVP_PKEY* pkey = nullptr;
    X509* cert = nullptr;
    PKCS12* p12 = nullptr;
    bool ok = false;

    EVP_PKEY_CTX* kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (kctx == nullptr || EVP_PKEY_keygen_init(kctx) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(kctx, 2048) <= 0 ||
        EVP_PKEY_keygen(kctx, &pkey) <= 0) {
        *error = "生成 RSA 私钥失败";
        EVP_PKEY_CTX_free(kctx);
        return false;
    }
    EVP_PKEY_CTX_free(kctx);

    cert = X509_new();
    if (cert == nullptr) {
        EVP_PKEY_free(pkey);
        *error = "创建证书对象失败";
        return false;
    }
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 20261203);
    X509_gmtime_adj(X509_getm_notBefore(cert), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert), 60L * 60L * 24L * 365L * 2L);
    X509_set_pubkey(cert, pkey);

    X509_NAME* subject = X509_get_subject_name(cert);
    X509_NAME_add_entry_by_txt(subject, "C", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("CN"), -1, -1, 0);
    X509_NAME_add_entry_by_txt(subject, "O", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("JianxPdf Test"), -1, -1, 0);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_UTF8,
                               reinterpret_cast<const unsigned char*>("张三"), -1, -1, 0);
    X509_set_issuer_name(cert, subject);
    if (X509_sign(cert, pkey, EVP_sha256()) <= 0) {
        *error = "自签证书失败";
    } else {
        p12 = PKCS12_create(password.c_str(), "jianxpdf test", pkey, cert, nullptr, 0, 0, 0, 0, 0);
        if (p12 == nullptr) {
            *error = "生成 PKCS#12 失败";
        } else {
            // 不用 i2d_PKCS12_fp：Windows 上 FILE* BIO 需要 OPENSSL_Applink，
            // 测试进程里没导出，会直接 Abort。先编码到内存再自己写文件。
            unsigned char* der = nullptr;
            const int derLen = i2d_PKCS12(p12, &der);
            if (derLen <= 0) {
                *error = "序列化 pfx 失败";
            } else {
                std::ofstream out;
#ifdef _WIN32
                out.open(pfxPath.wstring().c_str(), std::ios::binary);
#else
                out.open(pfxPath.string().c_str(), std::ios::binary);
#endif
                if (!out) {
                    *error = "写不了 pfx 文件";
                } else {
                    out.write(reinterpret_cast<const char*>(der), derLen);
                    ok = out.good();
                    if (!ok) *error = "写 pfx 失败";
                }
            }
            OPENSSL_free(der);
        }
    }

    if (p12 != nullptr) PKCS12_free(p12);
    if (cert != nullptr) X509_free(cert);
    if (pkey != nullptr) EVP_PKEY_free(pkey);
    return ok;
}

// 两页空白 PDF，第二页放一行字（篡改测试要改内容流里的字节）。
bool makeSamplePdf(const fs::path& path, std::string* error) {
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_UNLIMITED);
    if (ctx == nullptr) {
        *error = "无法创建 MuPDF 上下文";
        return false;
    }
    std::string asciiPath = path.string();
    bool ok = true;
    fz_document_writer* writer = nullptr;
    fz_font* font = nullptr;

    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        writer = fz_new_document_writer(ctx, asciiPath.c_str(), "pdf", nullptr);
        font = fz_new_base14_font(ctx, "Helvetica");

        for (int p = 0; p < 2; ++p) {
            fz_device* dev = fz_begin_page(ctx, writer, fz_make_rect(0, 0, 595, 842));
            fz_try(ctx) {
                fz_text* text = fz_new_text(ctx);
                fz_try(ctx) {
                    const char* line = (p == 0) ? "Page one - contract body." : "Page two - annex.";
                    fz_show_string(ctx, text, font, fz_make_matrix(12, 0, 0, -12, 60, 760), line, 0, 0,
                                   FZ_BIDI_LTR, FZ_LANG_UNSET);
                    const float black[3] = {0, 0, 0};
                    fz_fill_text(ctx, dev, text, fz_identity, fz_device_rgb(ctx), black, 1.0f,
                                 fz_default_color_params);
                }
                fz_always(ctx) { fz_drop_text(ctx, text); }
                fz_catch(ctx) { fz_rethrow(ctx); }
            }
            fz_always(ctx) { fz_end_page(ctx, writer); }
            fz_catch(ctx) { fz_rethrow(ctx); }
        }
    }
    fz_catch(ctx) {
        *error = fz_caught_message(ctx);
        ok = false;
    }

    if (writer != nullptr) {
        fz_try(ctx) { fz_close_document_writer(ctx, writer); }
        fz_catch(ctx) { ok = false; }
    }
    if (font != nullptr) fz_drop_font(ctx, font);
    fz_drop_context(ctx);
    return ok;
}

// 把文件中间某个字节翻转，模拟"签完之后有人改了内容"。
bool flipByteInRange(const fs::path& path, std::size_t offset) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    if (!f) return false;
    f.seekg(static_cast<std::streamoff>(offset));
    char c = 0;
    f.get(c);
    if (!f) return false;
    c = static_cast<char>(c ^ 0x01);
    f.seekp(static_cast<std::streamoff>(offset));
    f.put(c);
    return f.good();
}

// 认证签名要能在目录上看到 /Perms /DocMDP
bool hasDocMdpPerms(const fs::path& path) {
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (ctx == nullptr) return false;
    bool found = false;
    pdf_document* doc = nullptr;
    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        fz_document* fzdoc = nullptr;
        fz_try(ctx) { fzdoc = fz_open_document(ctx, path.string().c_str()); }
        fz_catch(ctx) { fzdoc = nullptr; }
        if (fzdoc == nullptr) fz_throw(ctx, FZ_ERROR_GENERIC, "open failed");
        doc = pdf_document_from_fz_document(ctx, fzdoc);
        pdf_obj* perms = pdf_dict_get(ctx, pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root)),
                                      PDF_NAME(Perms));
        found = pdf_dict_get(ctx, perms, PDF_NAME(DocMDP)) != nullptr;
        fz_drop_document(ctx, fzdoc);
        doc = nullptr;
    }
    fz_catch(ctx) { found = false; }
    fz_drop_context(ctx);
    return found;
}

}  // namespace

int main() {
    std::cout << "== 数字签名测试 ==\n";

    std::string why;
    if (!signatureAvailable(&why)) {
        std::cout << "  [skip] " << why << "\n";
        return 0;
    }

    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "jianxpdf-sign-test";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    const fs::path pfx = dir / "test.pfx";
    const fs::path src = dir / "in.pdf";
    const fs::path out1 = dir / "out1.pdf";
    const fs::path out2 = dir / "out2.pdf";
    const fs::path outCertify = dir / "certified.pdf";
    const std::string password = "test123";

    std::string error;
    check(makeTestPfx(pfx, password, &error), "生成自签证书与 .pfx " + error);
    check(makeSamplePdf(src, &error), "生成测试 PDF " + error);

    // 1) 证书信息
    auto cert = readCertificate(pfx, password);
    check(cert.ok(), "读取证书成功");
    if (cert.ok()) {
        check(cert.value().commonName == "张三", "证书 CN 是中文且没有乱码: " + cert.value().commonName);
        check(cert.value().selfSigned, "识别为自签证书");
        check(cert.value().keyBits == 2048, "密钥长度 2048");
        check(!cert.value().expired, "证书在有效期内");
    }
    auto badPwd = readCertificate(pfx, "wrong-password");
    check(!badPwd.ok(), "错误密码读取证书必须失败");

    // 2) 签名
    SignRequest req;
    req.pfxPath = pfx;
    req.pfxPassword = password;
    req.reason = "确认合同内容";
    req.location = "武汉";
    req.page = 0;
    req.rect = RectD{380, 740, 570, 802};

    const auto srcSize = fs::file_size(src, ec);
    Status signed1 = signPdf(src, out1, req);
    check(signed1.ok(), "签名成功 " + signed1.toString());
    if (!signed1.ok()) {
        std::cout << "  失败原因: " << signed1.message() << "\n";
        return 1;
    }
    check(fs::exists(out1), "输出文件已生成");
    check(fs::file_size(out1, ec) > srcSize, "签名后文件变大（追加了增量段）");
    check(fs::file_size(src, ec) == srcSize, "源文件一个字节都没动");

    auto sigs = verifySignatures(out1);
    check(sigs.ok(), "读取签名列表成功");
    if (sigs.ok()) {
        check(sigs.value().size() == 1, "有 1 条签名，实际 " + std::to_string(sigs.value().size()));
        if (!sigs.value().empty()) {
            const SignatureInfo& s = sigs.value()[0];
            check(s.hasSignature, "签名域已签");
            check(s.digestOk, "摘要校验通过");
            check(s.coversWholeDocument, "签名字节范围覆盖整个文件");
            check(s.signerName == "张三", "签名人取自证书 CN: " + s.signerName);
            check(s.reason == "确认合同内容", "原因写入签名字典: " + s.reason);
            check(s.location == "武汉", "地点写入签名字典: " + s.location);
            check(s.page == 1, "签名落在第 1 页");
            check(!s.signedAt.empty(), "签名时间已格式化: " + s.signedAt);
            check(!s.serial.empty(), "序列号已读出");
            check(s.selfSigned, "证书标记为自签");
        }
    }

    // 3) 篡改：改签名字节范围里的内容，摘要必须失败
    const fs::path tampered = dir / "tampered.pdf";
    fs::copy_file(out1, tampered, fs::copy_options::overwrite_existing, ec);
    check(flipByteInRange(tampered, 1200), "篡改测试文件（第 1200 字节取反）");
    auto tamperedSigs = verifySignatures(tampered);
    check(tamperedSigs.ok(), "篡改后仍能读签名列表");
    if (tamperedSigs.ok() && !tamperedSigs.value().empty()) {
        check(!tamperedSigs.value()[0].digestOk, "篡改后摘要校验必须失败");
        check(!tamperedSigs.value()[0].issue.empty(), "给出了校验不通过的原因: " +
                                                         tamperedSigs.value()[0].issue);
    }

    // 4) 第二签名：增量追加，旧签名不能失效
    SignRequest req2 = req;
    req2.displayName = "李四";
    req2.reason = "复核";
    req2.location = "";
    req2.page = 1;
    req2.rect = RectD{380, 740, 570, 802};
    Status signed2 = signPdf(out1, out2, req2);
    check(signed2.ok(), "在已签名文件上再签一次 " + signed2.toString());
    if (signed2.ok()) {
        auto two = verifySignatures(out2);
        check(two.ok() && two.value().size() == 2, "现在有 2 条签名");
        if (two.ok() && two.value().size() == 2) {
            check(two.value()[0].digestOk, "第一条签名仍然有效");
            check(!two.value()[0].coversWholeDocument, "第一条签名只覆盖前一版（之后被追加过）");
            check(two.value()[1].digestOk, "第二条签名有效");
            check(two.value()[1].coversWholeDocument, "第二条签名覆盖到文件末尾");
            check(two.value()[1].signerName == "李四", "第二条签名用了传入的显示名");
        }
    }

    // 5) 认证签名
    SignRequest reqCertify = req;
    reqCertify.certify = true;
    Status certified = signPdf(src, outCertify, reqCertify);
    check(certified.ok(), "认证签名成功 " + certified.toString());
    if (certified.ok()) {
        check(hasDocMdpPerms(outCertify), "目录上写了 /Perms /DocMDP");
        auto c = verifySignatures(outCertify);
        check(c.ok() && !c.value().empty() && c.value()[0].digestOk, "认证签名摘要校验通过");
    }

    // 6) 输出覆盖源文件要被拒绝
    SignRequest selfReq = req;
    Status selfOut = signPdf(src, src, selfReq);
    check(!selfOut.ok(), "拒绝把签名结果直接覆盖源文件");

    std::cout << (gFailures == 0 ? "全部通过\n" : "失败项: " + std::to_string(gFailures) + "\n");
    return gFailures == 0 ? 0 : 1;
}
