#include "redact_detect.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace pw {
namespace redact_detail {
namespace {

bool isDigit(char32_t c) { return c >= U'0' && c <= U'9'; }

bool isAsciiAlpha(char32_t c) {
    return (c >= U'A' && c <= U'Z') || (c >= U'a' && c <= U'z');
}

bool isAsciiAlnum(char32_t c) { return isDigit(c) || isAsciiAlpha(c); }

char32_t toUpperAscii(char32_t c) {
    return (c >= U'a' && c <= U'z') ? c - (U'a' - U'A') : c;
}

// CJK 统一表意文字（含扩展 A）：地址、人名、正文都落在这个范围
bool isCjk(char32_t c) {
    return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) ||
           (c >= 0xF900 && c <= 0xFAFF);
}

bool isNumberSeparator(char32_t c) {
    return c == U' ' || c == U'-' || c == U'－' || c == U'—' || c == U'–';
}

bool isEmailLocalChar(char32_t c) {
    return isAsciiAlnum(c) || c == U'.' || c == U'_' || c == U'%' || c == U'+' || c == U'-';
}

struct NumberToken {
    std::size_t begin = 0;
    std::size_t end = 0;
    std::vector<std::size_t> digits;  // 每个数字在 cells / text 里的下标
};

// 从 i 开始收一串数字，允许数字之间夹一个空格 / 短横（138 0013 8000、6222-0200-…）。
// 分隔符只有“前后都是数字”时才算数，避免把两段不相干的数字并成一个。
NumberToken collectNumber(const std::u32string& text, std::size_t i, std::size_t maxDigits = 32) {
    NumberToken t;
    t.begin = i;
    std::size_t p = i;
    while (p < text.size()) {
        const char32_t cp = text[p];
        if (isDigit(cp)) {
            if (t.digits.size() < maxDigits) t.digits.push_back(p);
            ++p;
            continue;
        }
        if (isNumberSeparator(cp) && !t.digits.empty() && p + 1 < text.size() &&
            isDigit(text[p + 1])) {
            ++p;
            continue;
        }
        break;
    }
    t.end = p;
    return t;
}

int digitValue(char32_t c) { return (c >= U'0' && c <= U'9') ? int(c - U'0') : -1; }

// 银行卡 Luhn 校验：能挡掉绝大多数“随手一串 16 位数字”的误判。
bool luhnOk(const std::u32string& text, const std::vector<std::size_t>& digits) {
    int sum = 0;
    bool dbl = false;
    for (std::size_t k = digits.size(); k > 0; --k) {
        int d = digitValue(text[digits[k - 1]]);
        if (d < 0) return false;
        if (dbl) {
            d *= 2;
            if (d > 9) d -= 9;
        }
        sum += d;
        dbl = !dbl;
    }
    return sum > 0 && sum % 10 == 0;
}

bool overlaps(const Match& a, const Match& b) {
    return a.begin < b.end && b.begin < a.end;
}

// 一个候选（尚未做重叠裁决）
struct Cand {
    std::size_t begin = 0;
    std::size_t end = 0;
    unsigned kind = 0;
};

void detectEmail(const std::u32string& text, std::vector<Cand>& out) {
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (!isAsciiAlnum(text[i])) continue;
        if (i > 0 && isEmailLocalChar(text[i - 1])) continue;  // 从 local part 的头开始

        std::size_t p = i;
        while (p < n && isEmailLocalChar(text[p]) && p - i < 64) ++p;
        if (p >= n || text[p] != U'@') continue;
        if (!isAsciiAlnum(text[p - 1])) continue;  // 本地部分不能以 . _ 等结尾

        std::size_t q = p + 1;
        bool sawDot = false;
        bool labelOk = true;
        std::size_t lastLabelBegin = q;
        while (q < n) {
            const char32_t cp = text[q];
            if (isAsciiAlnum(cp) || cp == U'-') {
                ++q;
                continue;
            }
            if (cp == U'.') {
                if (q == lastLabelBegin) {  // 空标签（"a@.com" / "a@b..com"）
                    labelOk = false;
                    break;
                }
                sawDot = true;
                lastLabelBegin = q + 1;
                ++q;
                continue;
            }
            break;
        }
        if (!labelOk || !sawDot || q == lastLabelBegin) continue;
        if (text[q - 1] == U'-') continue;
        if (q < n && (isAsciiAlnum(text[q]) || text[q] == U'.' || text[q] == U'-')) continue;

        // TLD 必须是 2–24 个字母
        const std::size_t tldLen = q - lastLabelBegin;
        if (tldLen < 2 || tldLen > 24) continue;
        bool tldAlpha = true;
        for (std::size_t k = lastLabelBegin; k < q; ++k) {
            if (!isAsciiAlpha(text[k])) tldAlpha = false;
        }
        if (!tldAlpha) continue;

        out.push_back({i, q, RedactEmail});
        i = q - 1;
    }
}

void detectIdCard(const std::u32string& text, std::vector<Cand>& out) {
    const std::size_t n = text.size();
    for (std::size_t i = 0; i + 17 < n; ++i) {
        if (!isDigit(text[i])) continue;
        if (i > 0 && isAsciiAlnum(text[i - 1])) continue;

        bool ok = true;
        for (std::size_t k = 0; k < 17 && ok; ++k) {
            if (!isDigit(text[i + k])) ok = false;
        }
        const char32_t last = text[i + 17];
        if (!ok || !(isDigit(last) || last == U'X' || last == U'x')) continue;
        if (i + 18 < n && isAsciiAlnum(text[i + 18])) continue;

        // 第 7–14 位是出生日期：格式不对的 18 位数字多半是订单号 / 卡号
        int year = 0;
        for (std::size_t k = 6; k <= 9; ++k) year = year * 10 + digitValue(text[i + k]);
        const int month = digitValue(text[i + 10]) * 10 + digitValue(text[i + 11]);
        const int day = digitValue(text[i + 12]) * 10 + digitValue(text[i + 13]);
        if (year < 1900 || year > 2099) continue;
        if (month < 1 || month > 12) continue;
        if (day < 1 || day > 31) continue;

        out.push_back({i, i + 18, RedactIdCard});
        i += 17;
    }
}

void detectPassport(const std::u32string& text, std::vector<Cand>& out) {
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (!isAsciiAlpha(text[i])) continue;
        if (i > 0 && isAsciiAlnum(text[i - 1])) continue;

        const char32_t first = toUpperAscii(text[i]);
        const bool knownPrefix = first == U'E' || first == U'G' || first == U'D' ||
                                 first == U'S' || first == U'P' || first == U'H';

        // 形式一：E/G/D/S/P/H + 8 位数字（现行普通护照 / 旧版护照）
        if (knownPrefix && i + 8 < n) {
            bool eight = true;
            for (std::size_t k = 1; k <= 8; ++k) {
                if (!isDigit(text[i + k])) eight = false;
            }
            const bool tailOk = (i + 9 >= n) || !isAsciiAlnum(text[i + 9]);
            if (eight && tailOk) {
                out.push_back({i, i + 9, RedactPassport});
                i += 8;
                continue;
            }
        }

        // 形式二：两位字母 + 7–8 位数字（部分公务 / 外交护照）
        if (i + 1 >= n || !isAsciiAlpha(text[i + 1])) continue;
        for (int len = 8; len >= 7; --len) {  // 2 字母 + len 位数字
            if (i + 1 + static_cast<std::size_t>(len) >= n) continue;
            bool digits = true;
            for (int k = 0; k < len; ++k) {
                if (!isDigit(text[i + 2 + static_cast<std::size_t>(k)])) digits = false;
            }
            const std::size_t end = i + 2 + static_cast<std::size_t>(len);
            if (!digits) continue;
            if (end < n && isAsciiAlnum(text[end])) continue;
            out.push_back({i, end, RedactPassport});
            i = end - 1;
            break;
        }
    }
}

void detectPhone(const std::u32string& text, std::vector<Cand>& out) {
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (!isDigit(text[i])) continue;
        if (i > 0 && isAsciiAlnum(text[i - 1])) continue;

        const NumberToken tok = collectNumber(text, i, 12);
        if (tok.digits.size() != 11) continue;
        const char32_t d0 = text[tok.digits[0]];
        const char32_t d1 = text[tok.digits[1]];
        if (d0 != U'1' || d1 < U'3' || d1 > U'9') continue;
        if (tok.end < n && isAsciiAlnum(text[tok.end])) continue;

        // 前缀 +86 / 86 也算号码的一部分，一起盖掉
        std::size_t begin = i;
        if (i >= 3 && text[i - 1] == U'6' && text[i - 2] == U'8' &&
            (text[i - 3] == U'+' || text[i - 3] == U'＋')) {
            if (i < 4 || !isAsciiAlnum(text[i - 4])) begin = i - 3;
        } else if (i >= 2 && text[i - 1] == U'6' && text[i - 2] == U'8') {
            if (i < 3 || !isAsciiAlnum(text[i - 3])) begin = i - 2;
        }

        out.push_back({begin, tok.end, RedactPhone});
        i = tok.end - 1;
    }
}

void detectBankCard(const std::u32string& text, std::vector<Cand>& out) {
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (!isDigit(text[i])) continue;
        if (i > 0 && isAsciiAlnum(text[i - 1])) continue;

        const NumberToken tok = collectNumber(text, i, 24);
        if (tok.digits.size() < 16 || tok.digits.size() > 19) continue;
        if (tok.end < n && isAsciiAlnum(text[tok.end])) continue;
        if (!luhnOk(text, tok.digits)) continue;

        out.push_back({i, tok.end, RedactBankCard});
        i = tok.end - 1;
    }
}

// ---- 地址 -----------------------------------------------------------------
// 中文地址没有固定分隔符，只能靠“行政层级 + 门牌”的结构判断。这里的取舍：
//   有 省/自治区，或 市 + 区/县/镇/乡 的层级链；
//   并且带门牌/道路等细节词或数字（纯“湖北省武汉市洪山区”这种三段式也收）。
// 拿不准的（只有“市区”两个字、整段没有层级）不盖，避免把正文整段涂黑。

const std::vector<std::u32string>& levels() {
    static const std::vector<std::u32string> list = {U"特别行政区", U"自治区", U"街道",
                                                    U"省",         U"市",     U"区",
                                                    U"县",         U"镇",     U"乡",
                                                    U"村"};
    return list;
}

const std::vector<std::u32string>& details() {
    static const std::vector<std::u32string> list = {
        U"单元", U"小区", U"大厦", U"广场", U"大道", U"路", U"街", U"巷",
        U"号",   U"楼",   U"栋",   U"室",   U"层",   U"苑", U"园", U"里",
        U"弄"};
    return list;
}

bool matchKeyword(const std::u32string& text, std::size_t pos, const std::u32string& kw) {
    return pos + kw.size() <= text.size() && text.compare(pos, kw.size(), kw) == 0;
}

bool isAddressChar(char32_t c) {
    return isCjk(c) || isDigit(c) || isAsciiAlpha(c) || c == U'-' || c == U'#' || c == U'·' ||
           c == U'－';
}

// 往回找地址的开头时，碰到这些“标签字”就停：地址湖北省… / 联系电话… / 身份证号…
bool isAddressStopChar(char32_t c) {
    static const std::u32string stops =
        U"址系联话机手邮箱名称人户单位公司注册编证";
    return stops.find(c) != std::u32string::npos;
}

void detectAddress(const std::u32string& text, std::vector<Cand>& out) {
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (!isAddressChar(text[i])) continue;
        std::size_t runEnd = i;
        bool hasDigit = false;
        while (runEnd < n && isAddressChar(text[runEnd])) {
            if (isDigit(text[runEnd])) hasDigit = true;
            ++runEnd;
        }

        // ---- 在一个连续段里找层级词与细节词 ----
        std::size_t firstLevel = std::u32string::npos;
        std::size_t lastLevelEnd = std::u32string::npos;
        int levelCount = 0;
        bool hasProvince = false;
        bool hasCity = false;
        bool hasDistrict = false;
        for (std::size_t p = i; p < runEnd; ++p) {
            for (const std::u32string& kw : levels()) {
                if (!matchKeyword(text, p, kw)) continue;
                if (firstLevel == std::u32string::npos) firstLevel = p;
                lastLevelEnd = p + kw.size();
                ++levelCount;
                if (kw == U"省" || kw == U"自治区" || kw == U"特别行政区") hasProvince = true;
                if (kw == U"市") hasCity = true;
                if (kw == U"区" || kw == U"县" || kw == U"镇" || kw == U"乡" || kw == U"街道" ||
                    kw == U"村") {
                    hasDistrict = true;
                }
                p += kw.size() - 1;
                break;
            }
        }
        if (firstLevel == std::u32string::npos) {
            i = runEnd;
            continue;
        }

        std::size_t lastDetailEnd = std::u32string::npos;
        int detailCount = 0;
        for (std::size_t p = i; p < runEnd; ++p) {
            for (const std::u32string& kw : details()) {
                if (!matchKeyword(text, p, kw)) continue;
                lastDetailEnd = p + kw.size();
                ++detailCount;
                p += kw.size() - 1;
                break;
            }
        }

        const bool administrativeChain = hasProvince || (hasCity && hasDistrict);
        const bool hasDetail = detailCount > 0;
        const bool strong =
            (administrativeChain && (hasDetail || hasDigit)) ||
            (hasProvince && levelCount >= 3);  // 湖北省武汉市洪山区（没有门牌也收）
        if (!strong) {
            i = runEnd;
            continue;
        }

        // ---- 定开头：从第一个层级词往回带上省份名，最多 7 个字 ----
        std::size_t begin = firstLevel;
        for (int step = 0; step < 7 && begin > i; ++step) {
            const char32_t prev = text[begin - 1];
            if (!isCjk(prev) || isAddressStopChar(prev)) break;
            --begin;
        }

        // ---- 定结尾：最后一个细节词；没有细节词就收在最后一个层级词后 8 个字内 ----
        std::size_t end = (lastDetailEnd != std::u32string::npos) ? lastDetailEnd
                                                                 : std::min(runEnd, lastLevelEnd + 8);
        if (end <= begin) {
            i = runEnd;
            continue;
        }

        const std::size_t span = end - begin;
        if (span < 6 || span > 60) {
            i = runEnd;
            continue;
        }

        out.push_back({begin, end, RedactAddress});
        i = runEnd;
    }
}

}  // namespace

std::vector<Match> detectSensitive(const std::vector<Cell>& cells, unsigned kinds) {
    std::vector<Match> result;
    if (cells.empty() || kinds == 0) return result;

    std::u32string text;
    text.reserve(cells.size());
    for (const Cell& c : cells) text.push_back(c.cp);

    // 先认结构最死的（邮箱、身份证、护照），再认号码，最后认地址：
    // 后面的候选只要和已保留的命中重叠就整条丢掉，避免同一块内容叠两层黑框。
    std::vector<Cand> cands;
    if ((kinds & RedactEmail) != 0) detectEmail(text, cands);
    if ((kinds & RedactIdCard) != 0) detectIdCard(text, cands);
    if ((kinds & RedactPassport) != 0) detectPassport(text, cands);
    if ((kinds & RedactPhone) != 0) detectPhone(text, cands);
    if ((kinds & RedactBankCard) != 0) detectBankCard(text, cands);
    if ((kinds & RedactAddress) != 0) detectAddress(text, cands);

    std::vector<Match> kept;
    for (const Cand& c : cands) {
        Match m{c.begin, c.end, c.kind};
        bool clash = false;
        for (const Match& k : kept) {
            if (overlaps(m, k)) {
                clash = true;
                break;
            }
        }
        if (!clash) kept.push_back(m);
    }

    std::sort(kept.begin(), kept.end(),
              [](const Match& a, const Match& b) { return a.begin < b.begin; });

    // 去掉完全重复的区间（同一区间被同一类型多次命中的极端情况）
    result.reserve(kept.size());
    for (const Match& m : kept) {
        if (!result.empty() && result.back().begin == m.begin && result.back().end == m.end) {
            continue;
        }
        result.push_back(m);
    }
    return result;
}

}  // namespace redact_detail
}  // namespace pw
