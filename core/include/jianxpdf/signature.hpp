#pragma once

// PDF 数字签名（PKCS#7 / CMS detached，/SubFilter /adbe.pkcs7.detached）。
//
// 签名不是"画个章"：它把签名时刻的整个文件字节用证书私钥签一遍，之后任何一字节改动
// 都会让校验失败。所以：
//   * 产物写到另一个文件（output），源文件一个字节都不动；
//   * 新签名以**增量更新**的方式追加，已经签过名的文档再签一次，旧签名仍然有效；
//   * 需要 OpenSSL（读写 .pfx/.p12、生成 CMS、校验摘要）；没编进来时
//     signatureAvailable() 返回 false，调用方据此把入口置灰并说明原因。
//
// 证书格式只认 PKCS#12（.pfx / .p12，Windows 上导出证书时默认就是这个）。
// 想用 Windows 证书store里"当前用户 → 个人"的证书，先在 certmgr.msc 里导出成 .pfx。

#include <string>
#include <vector>

#include "jianxpdf/config.hpp"
#include "jianxpdf/edit.hpp"
#include "jianxpdf/result.hpp"

namespace pw {

// .pfx/.p12 里的证书信息，用于在界面上"先看清楚再签"。
struct CertificateInfo {
    std::string subject;      // 完整 DN（RFC 2253 风格，UTF-8）
    std::string issuer;
    std::string commonName;   // CN，界面上默认拿它当签名人显示名
    std::string organization; // O
    std::string email;        // emailAddress
    std::string serial;       // 十六进制
    std::string notBefore;    // "2026-01-01 00:00:00 UTC"
    std::string notAfter;
    int keyBits = 0;          // RSA 位数；EC 证书为 0
    bool selfSigned = false;  // 自签证书（自己用 openssl 生成的测试证书就是这种）
    bool expired = false;     // 当前时间已过期 / 还没生效
};

// 签名外观（那块"谁在什么时候签的"面板）落在页面的哪个角。
// Custom 才看 SignRequest::rect；Invisible 是无外观的纯数字签名（还在，只是看不见）。
enum class SignaturePlacement {
    Custom = 0,
    BottomRight,
    BottomLeft,
    TopRight,
    TopLeft,
    Invisible,
};

// 一次签名请求。
struct SignRequest {
    fs::path pfxPath;          // 证书文件（.pfx / .p12）
    std::string pfxPassword;   // 证书密码；空 = 无密码
    std::string displayName;   // /Name；空 = 取证书 CN
    std::string reason;        // /Reason，例如"确认合同内容"
    std::string location;      // /Location，例如"武汉"
    std::string contactInfo;   // /ContactInfo
    int page = 0;              // 0 基页码
    // 外观位置：按角放时用下面的 width/height/margin 在页面里算矩形，
    // Custom 时用 rect（显示空间：左上原点、y 向下）。
    SignaturePlacement placement = SignaturePlacement::BottomRight;
    RectD rect;
    double width = 190.0;      // 面板宽（pt，显示空间）
    double height = 62.0;      // 面板高
    double margin = 16.0;      // 距页边距
    // 认证签名（DocMDP）：签完即锁定文档，之后任何修改都会让阅读器报"文档已被修改"。
    // 合同/公文场景建议打开；需要留出"还能填表"的余地时关掉。
    bool certify = false;
    std::string readPassword;  // 源 PDF 的打开密码（加密文档请先解密）
};

// 文档里已有的一条签名，以及校验结论。
struct SignatureInfo {
    std::string fieldName;         // /T 域名，例如 Signature1
    std::string signerName;        // /Name，取不到就用证书 CN
    std::string distinguishedName; // 证书主体 DN
    std::string reason;
    std::string location;
    std::string signedAt;          // /M，已格式化成 "2026-12-03 10:22:31"
    std::string issuer;
    std::string serial;
    std::string certNotAfter;
    int page = 0;                  // 1 基页码；0 = 不在任何页面上（纯字段签名）

    bool hasSignature = false;     // 字段是否真的签过（空签名域为 false）
    bool digestOk = false;         // 摘要 + 签名值校验通过 = 文件没被改过
    bool certificateTrusted = false;
    bool selfSigned = false;
    bool coversWholeDocument = false; // 签名字节范围覆盖到文件末尾（之后没被追加内容）
    std::string issue;             // 校验不通过时的说明；空 = 没问题
};

// 当前构建是否带签名能力。false 时 why 里是可展示的原因。
bool signatureAvailable(std::string* why = nullptr);

// 读证书信息（不签任何东西）。密码错误 / 文件损坏都返回 InvalidArgument。
Result<CertificateInfo> readCertificate(const fs::path& pfxPath, const std::string& password);

// 给 input 追加一条数字签名，写到 output。源文件不动。
// 已加密的文档返回 Unsupported（先用「加密 / 解密」去掉密码再签）。
Status signPdf(const fs::path& input, const fs::path& output, const SignRequest& request);

// 列出文档里所有签名域并逐条校验。
// 没有签名域返回空表（不是错误）；文档打不开 / 需要密码才是错误。
Result<std::vector<SignatureInfo>> verifySignatures(const fs::path& input,
                                                    const std::string& password = std::string());

}  // namespace pw
