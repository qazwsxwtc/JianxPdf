#include "jianxpdf/edit.hpp"

#include <algorithm>
#include <cctype>

namespace pw {

namespace {

// 认得的写法：PDF 规范名（大小写不敏感）、中文界面名、常见别名
struct StampAlias {
    const char* alias;
    const char* name;
};

const StampAlias kStampAliases[] = {
    {"approved", "Approved"},
    {"已批准", "Approved"},
    {"批准", "Approved"},
    {"experimental", "Experimental"},
    {"实验性", "Experimental"},
    {"notapproved", "NotApproved"},
    {"未批准", "NotApproved"},
    {"不批准", "NotApproved"},
    {"asis", "AsIs"},
    {"原样", "AsIs"},
    {"expired", "Expired"},
    {"已过期", "Expired"},
    {"过期", "Expired"},
    {"notforpublicrelease", "NotForPublicRelease"},
    {"仅内部", "NotForPublicRelease"},
    {"不对外", "NotForPublicRelease"},
    {"confidential", "Confidential"},
    {"机密", "Confidential"},
    {"保密", "Confidential"},
    {"final", "Final"},
    {"最终版", "Final"},
    {"定稿", "Final"},
    {"sold", "Sold"},
    {"已售出", "Sold"},
    {"departmental", "Departmental"},
    {"部门", "Departmental"},
    {"forcomment", "ForComment"},
    {"征求意见", "ForComment"},
    {"待批", "ForComment"},
    {"topsecret", "TopSecret"},
    {"绝密", "TopSecret"},
    {"draft", "Draft"},
    {"草稿", "Draft"},
    {"forpublicrelease", "ForPublicRelease"},
    {"公开发布", "ForPublicRelease"},
    {"可公开", "ForPublicRelease"},
};

}  // namespace

std::string normalizeStampName(const std::string& name) {
    std::string trimmed = name;
    trimmed.erase(std::remove_if(trimmed.begin(), trimmed.end(),
                                 [](unsigned char c) { return c == ' ' || c == '\t'; }),
                  trimmed.end());
    if (trimmed.empty()) return std::string();

    std::string lower = trimmed;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const StampAlias& a : kStampAliases) {
        if (lower == a.alias) return a.name;
    }
    return std::string();
}

}  // namespace pw
