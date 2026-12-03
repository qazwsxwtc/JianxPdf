// 数字签名的"没编进来"版实现。
//
// 真实实现放在 pdf_backend_mupdf.cpp：它要复用那里的路径桥接（中文文件名）、
// 页面坐标变换和非嵌入 CJK 字体，签名本身又必须同时有 MuPDF 和 OpenSSL。
// 所以只有"两个依赖缺一个"时，才由这个文件补上空实现，让 UI/CLI 能明确说
// "当前构建不支持"，而不是链接失败或者悄悄签出一个坏文件。

#include "jianxpdf/i18n.hpp"
#include "jianxpdf/signature.hpp"

#if !defined(JIANXPDF_HAVE_MUPDF) || !defined(JIANXPDF_HAVE_OPENSSL)

namespace pw {

bool signatureAvailable(std::string* why) {
    if (why != nullptr) {
#if !defined(JIANXPDF_HAVE_MUPDF)
        *why = pw::i18n::t("当前构建未启用 MuPDF，无法做数字签名");
#else
        *why = pw::i18n::t("当前构建未启用 OpenSSL，无法做数字签名（重新配置时打开 JIANXPDF_WITH_OPENSSL）");
#endif
    }
    return false;
}

Result<CertificateInfo> readCertificate(const fs::path&, const std::string&) {
    std::string why;
    signatureAvailable(&why);
    return Status::error(ErrorCode::BackendMissing, why);
}

Status signPdf(const fs::path&, const fs::path&, const SignRequest&) {
    std::string why;
    signatureAvailable(&why);
    return Status::error(ErrorCode::BackendMissing, why);
}

Result<std::vector<SignatureInfo>> verifySignatures(const fs::path&, const std::string&) {
    std::string why;
    signatureAvailable(&why);
    return Status::error(ErrorCode::BackendMissing, why);
}

}  // namespace pw

#endif  // 没有 MuPDF 或没有 OpenSSL
