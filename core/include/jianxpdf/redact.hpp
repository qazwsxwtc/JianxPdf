#pragma once

#include "jianxpdf/result.hpp"

namespace pw {

// ---------------------------------------------------------------------------
// 红敏脱敏（敏感信息遮盖）
//
// 在页面文字里按规则找手机号 / 身份证号 / 银行卡号 / 护照号 / 邮箱 / 地址，
// 命中处做**真删除**（redaction：原文字从内容流里抹掉）并压一块黑底，
// 不是简单盖一层白框——盖白框的文字仍能被选中复制，等于没脱敏。
//
// 六类可以任选，至少选一类；多选时一次扫描同时处理。
// ---------------------------------------------------------------------------
enum RedactKind : unsigned {
    RedactPhone = 1u << 0,     // 手机号（11 位，可带 +86 与空格/短横分隔）
    RedactIdCard = 1u << 1,    // 身份证号（18 位，末位可为 X）
    RedactBankCard = 1u << 2,  // 银行卡号（16–19 位，过 Luhn 校验）
    RedactPassport = 1u << 3,  // 护照号（E/G/D/S/P/H + 8 位，或两位字母 + 7–8 位）
    RedactEmail = 1u << 4,     // 邮箱
    RedactAddress = 1u << 5,   // 地址（省/市/区县 + 路/街/号等结构）
};

constexpr unsigned kRedactAllKinds = 0x3Fu;

// 一次脱敏的参数。kinds 必须非 0。
struct RedactOptions {
    unsigned kinds = 0;
};

// 一次脱敏的统计。total = 0 表示没有检测到所选类型的敏感信息，此时不会生成输出文件。
struct RedactReport {
    int pages = 0;       // 有命中的页数
    int total = 0;       // 命中总处数
    int phone = 0;
    int idCard = 0;
    int bankCard = 0;
    int passport = 0;
    int email = 0;
    int address = 0;
};

}  // namespace pw
