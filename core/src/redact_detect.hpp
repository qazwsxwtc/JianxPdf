#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "jianxpdf/edit.hpp"
#include "jianxpdf/redact.hpp"

namespace pw {
namespace redact_detail {

// 页面文字流里的一“格”：一个码位 + 它在页面显示空间的外接框。
// 换行 / 词间补的空格没有自己的框（hasRect = false），只参与规则匹配。
struct Cell {
    char32_t cp = 0;
    RectD rect;
    bool hasRect = false;
};

// 一处命中：cells 的下标区间 [begin, end)，以及所属类型（RedactKind 单值）。
struct Match {
    std::size_t begin = 0;
    std::size_t end = 0;
    unsigned kind = 0;
};

// 按勾选的类型做纯规则识别。matches 按 begin 升序、互不重叠。
// 规则都是“宁可少盖、不乱盖”的方向：拿不准的格式直接放过。
std::vector<Match> detectSensitive(const std::vector<Cell>& cells, unsigned kinds);

}  // namespace redact_detail
}  // namespace pw
