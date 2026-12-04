#pragma once

#include <memory>
#include <string>
#include <vector>

#include "jianxpdf/config.hpp"
#include "jianxpdf/edit.hpp"
#include "jianxpdf/page_ops.hpp"
#include "jianxpdf/raster.hpp"
#include "jianxpdf/redact.hpp"
#include "jianxpdf/result.hpp"

namespace pw {

struct PageInfo {
    int index = 0;              // 0 基
    double widthPt = 0.0;
    double heightPt = 0.0;
    double rotationDeg = 0.0;
};

struct DocumentInfo {
    int pageCount = 0;
    bool encrypted = false;
    std::string title;
    std::string author;
    std::string backendName;    // "mupdf" / "stub"
};

// 一页文字的逐字版面：预览里"按住拖动选字、Ctrl+C 复制"就靠它。
//   rect 是显示空间 pt（左上原点、y 向下），与框选 / 批注 / OCR 同一套坐标，乘 zoom 即像素；
//   line 相同的字符在同一行，值随阅读顺序（块 → 行）递增，用来判断换行、按行合并高亮块；
//   text 是 UTF-8：一个连字（ﬁ）或带组合符号的字符可能占多个码位，选中时整块当一个字；
//   size 是字号（pt），只给"两个词之间的空隙算不算空格"用。
struct TextChar {
    std::string text;
    RectD rect;
    int line = 0;
    double size = 0.0;
};

// 在页面上叠加一张图片（手写签名 / 印章 / 图标）。
// 与 imageWatermark 的区别：不铺满、不平铺，位置和大小完全由 rect 决定；
// 与 replaceImage 的区别：不铺白底、不抹原文，只是把图片叠在原有内容上面。
// 坐标是页面显示空间 pt（左上原点、y 向下），与预览框选、批注一致。
struct ImageStampSpec {
    int page = 0;             // 0 基页号
    RectD rect;               // 落位矩形（显示空间 pt）
    fs::path imagePath;       // PNG / JPG / BMP；PNG 的透明通道会保留
    bool keepAspect = true;   // true = 等比装进 rect 并居中；false = 拉伸铺满 rect
    double opacity = 1.0;     // 0..1，半透明签名用
    double rotateDeg = 0.0;   // 顺时针旋转角度，绕 rect 中心
};

// 单份已打开的 PDF。所有方法都是 const/无状态，方便 UI 多线程渲染同一文档。
class IPdfDocument {
public:
    virtual ~IPdfDocument() = default;

    virtual const DocumentInfo& info() const = 0;
    virtual Status pageInfo(int pageIndex, PageInfo* out) const = 0;
    // 逐页纯文本；页码越界返回 InvalidArgument
    virtual Status pageText(int pageIndex, std::string* out) const = 0;
    // 逐字版面（见 TextChar）：给预览的"选中 / 复制"定位用，返回顺序即阅读顺序。
    // 没有文字层的扫描件返回空表、仍然是成功——界面上表现为"这页选不中字"。
    virtual Status pageTextLayout(int pageIndex, std::vector<TextChar>* out) const = 0;
    // zoom=1.0 表示 72dpi; 长边超过 Config::renderMaxSide 时后端自行降采样
    virtual Status renderPage(int pageIndex, float zoom, RasterImage* out) const = 0;
};

// PDF 后端抽象。当前只实现 MuPDF 一家，但接口留了扩展位（比如以后接 pdfium 做预览）。
class IPdfBackend {
public:
    virtual ~IPdfBackend() = default;

    virtual std::string name() const = 0;
    virtual bool available() const = 0;
    virtual std::string unavailableReason() const { return std::string(); }

    // password 为空表示不做解密尝试。加密文档在密码缺失或错误时返回 IoError，
    // 消息里会区分"需要密码"和"密码错误"。已成功解密的文档 info().encrypted 仍为 true。
    virtual Result<std::shared_ptr<IPdfDocument>> open(const fs::path& path,
                                                       const std::string& password = std::string()) = 0;

    // 文档级操作：合并 / 拆分 / 抽取页面 / 水印。都通过「重写到新 PDF」实现，不改源文件。
    virtual Status merge(const std::vector<fs::path>& inputs, const fs::path& output) = 0;
    // 按页数拆成多个 PDF。password 是加密源文件的打开密码，未加密留空。
    virtual Status split(const fs::path& input, const fs::path& outDir, int pagesPerFile,
                         const std::string& password = std::string()) = 0;
    // 抽取指定页另存为新 PDF。pages 是 0 基索引，按传入顺序排版（不是升序也行，用于重排）。
    virtual Status extract(const fs::path& input, const fs::path& output, const std::vector<int>& pages,
                           const std::string& password = std::string()) = 0;
    // 文字水印。position 决定摆放方式：
    //   九宫格单条：top-left / top-center / top-right / middle-left / center /
    //               middle-right / bottom-left / bottom-center / bottom-right
    //   单条斜放：center-diagonal（45°）
    //   铺满整页：tile-horizontal（水平网格） / tile-diagonal（45° 斜向网格，经典"机密"）
    //   opacity 0..1。未知值按 top-left 处理。
    virtual Status watermark(const fs::path& input, const fs::path& output, const std::string& text,
                             float opacity, const std::string& position = "top-left") = 0;

    // 图片水印（PNG/JPG/BMP/TIFF，PNG 的透明通道会保留）。
    //   opacity 0..1；scale 是水印宽度相对页面宽度的比例（0.05..1.0）；
    //   tile=true 时在整页按网格平铺（间距 = 水印宽的 1.6 倍），否则居中单张。
    virtual Status imageWatermark(const fs::path& input, const fs::path& output,
                                  const fs::path& image, float opacity, float scale, bool tile,
                                  const std::string& password = std::string()) = 0;

    // ---- 页面装配：删除 / 重排 / 旋转 / 裁剪 / 插入 全靠这一张表 ----
    // pages 里每一项决定输出的一页；空白页 source 为空。
    virtual Status assemble(const std::vector<PageRef>& pages, const fs::path& output,
                            const std::string& password = std::string()) = 0;

    // 图片转 PDF：每张图一页
    virtual Status imagesToPdf(const std::vector<ImagePage>& images, const fs::path& output) = 0;

    // 元数据读 / 写
    virtual Result<DocumentMetadata> metadata(const fs::path& path,
                                              const std::string& password = std::string()) = 0;
    virtual Status setMetadata(const fs::path& input, const fs::path& output,
                               const DocumentMetadata& meta,
                               const std::string& password = std::string()) = 0;

    // 加密（AES-128）/ 解密
    virtual Status encrypt(const fs::path& input, const fs::path& output,
                           const std::string& userPassword, const std::string& ownerPassword,
                           int permissions, const std::string& readPassword = std::string()) = 0;
    virtual Status decrypt(const fs::path& input, const fs::path& output,
                           const std::string& password = std::string()) = 0;

    // 压缩：字体子集化 + 流压缩 + 垃圾回收
    virtual Status compress(const fs::path& input, const fs::path& output,
                            const std::string& password = std::string()) = 0;

    // OCR：逐页渲染成位图 → 交给 OCR 引擎识别 → 把识别结果写成**不可见文字层**（/Tr 3）
    // 免得图上多出可见文字，同时 Ctrl+F 能搜到、能选中复制；另外可导出整份纯文本。
    //   language      BCP-47 语言标签（"zh-Hans-CN" / "en-US" / 空 = 跟随系统）
    //   generatePdf   是否写回一份可检索 PDF（outputPdf 为空则跳过）
    //   generateTxt   是否导出纯文本（outputTxt 为空则跳过）
    // 引擎不可用时返回 BackendMissing，消息里说明缺什么。
    virtual Status ocr(const fs::path& input, const fs::path& outputPdf, const fs::path& outputTxt,
                       const std::string& language, bool generatePdf, bool generateTxt,
                       const std::string& password = std::string()) = 0;

    // ---- 编辑与批注类（数据类型见 jianxpdf/edit.hpp） ----
    // 坐标统一是“页面显示空间 pt”（原点在页面左上、y 向下），与预览区和 OCR 一致。

    // 新建批注：高亮 / 下划线 / 删除线 / 波浪线 / 便签 / 文本框 / 手绘 /
    // 矩形 / 圆形 / 线条 / 印章。改已有批注走 updateAnnotations。
    // 批注只是叠加对象，原页内容一个字节都不改；产物写到 output，不动 input。
    virtual Status annotate(const fs::path& input, const fs::path& output,
                            const std::vector<AnnotSpec>& annots,
                            const std::string& password = std::string()) = 0;

    // 列出文档里的批注（page = -1 表示全文档）。坐标已换成显示空间 pt；
    // id 是 PDF 对象号，改 / 删时用它定位。链接、表单等非批注对象不返回。
    virtual Result<std::vector<AnnotInfo>> listAnnotations(
        const fs::path& input, int page = -1,
        const std::string& password = std::string()) = 0;

    // 修改已有批注（按 AnnotEdit::id 定位），另存到 output。
    virtual Status updateAnnotations(const fs::path& input, const fs::path& output,
                                     const std::vector<AnnotEdit>& edits,
                                     const std::string& password = std::string()) = 0;

    // 删除批注（按 id 定位），另存到 output。ids 里找不到的会被跳过。
    virtual Status deleteAnnotations(const fs::path& input, const fs::path& output,
                                     const std::vector<int>& ids,
                                     const std::string& password = std::string()) = 0;

    // 在指定区域加超链接：外链（https://… / mailto:…）或文档内跳转（"#page=3"、"第3页"）。
    virtual Status addLink(const fs::path& input, const fs::path& output, const LinkSpec& link,
                           const std::string& password = std::string()) = 0;

    // 列出文档里的可填写字段（AcroForm）；没有表单就返回空表。
    virtual Result<std::vector<FormField>> formFields(const fs::path& input,
                                                     const std::string& password = std::string()) = 0;

    // 按字段名填值（文本 / 下拉 / 勾选），并把外观刷新成静态内容。
    virtual Status fillForm(const fs::path& input, const fs::path& output,
                            const std::vector<FieldValue>& values,
                            const std::string& password = std::string()) = 0;

    // 在页面上新建可交互表单字段（文本 / 勾选 / 下拉）。
    virtual Status createForm(const fs::path& input, const fs::path& output,
                              const std::vector<FieldSpec>& fields,
                              const std::string& password = std::string()) = 0;

    // 搜文本，返回所有命中的页号与外接框（page = -1 表示整个文档）。
    virtual Result<std::vector<TextHit>> findText(const fs::path& input, const std::string& needle,
                                                  int page = -1,
                                                  const std::string& password = std::string()) = 0;

    // 批量替换：命中处先 redaction（真删原文字），再在原框里写新文字。
    virtual Status replaceText(const fs::path& input, const fs::path& output,
                               const std::string& find, const std::string& replace,
                               const ReplaceOptions& opts = ReplaceOptions(),
                               const std::string& password = std::string()) = 0;

    // 替换图片：抹掉指定矩形里的图像，再把新图按矩形等比铺进去。
    virtual Status replaceImage(const fs::path& input, const fs::path& output, int page,
                                const RectD& rect, const fs::path& imagePath,
                                const std::string& password = std::string()) = 0;

    // 红敏脱敏：按规则找手机号 / 身份证 / 银行卡 / 护照号 / 邮箱 / 地址（见 RedactOptions），
    // 命中处做**真删除**（redaction）并压黑块，再另存到 output，不动 input。
    // 只认文字层：扫描件请先用 OCR 生成文字层。kinds = 0 返回 InvalidArgument。
    // 一处都没命中时返回成功、report->total == 0，且不会生成 output。
    virtual Status redactSensitive(const fs::path& input, const fs::path& output,
                                   const RedactOptions& options,
                                   const std::string& password = std::string(),
                                   RedactReport* report = nullptr) = 0;

    // 按矩形就地改写：只处理 page（0 基）上 rect 里那一块——先铺白底盖掉原文再写新字，
    // 不动这一块以外的东西，也不去整篇搜同一个词（与 replaceText 的分工就在这里）。
    // opts.deleteOnly 时只盖不写，等于"删掉这块文字"。
    virtual Status replaceTextAt(const fs::path& input, const fs::path& output, int page,
                                 const RectD& rect, const std::string& text,
                                 const ReplaceOptions& opts = ReplaceOptions(),
                                 const std::string& password = std::string()) = 0;

    // 在矩形里插入新文字：不铺白底、不碰原文，用于"预览里拖个框直接打字"。
    // opts.fontSize = 0 时按框高自适应；新文字比框宽时缩字号，而不是横向压扁。
    virtual Status addTextAt(const fs::path& input, const fs::path& output, int page,
                             const RectD& rect, const std::string& text,
                             const ReplaceOptions& opts = ReplaceOptions(),
                             const std::string& password = std::string()) = 0;

    // 书签 / 目录（/Outlines）。读出来是扁平列表（level 表示层级，page 1 基）。
    // 没有目录的文档返回空表，不是错误。
    virtual Result<std::vector<OutlineItem>> outline(const fs::path& input,
                                                     const std::string& password = std::string()) = 0;

    // 整棵目录树按 items 重建（先删掉原有全部项再按 level 逐项插入），写到 output。
    // items 为空等于"清空目录"。
    virtual Status setOutline(const fs::path& input, const fs::path& output,
                              const std::vector<OutlineItem>& items,
                              const std::string& password = std::string()) = 0;

    // 在页面上叠一张图片（手写签名 / 印章）：见上面的 ImageStampSpec。
    // 只改 output，input 不动；加密文档需给 password。
    virtual Status stampImage(const fs::path& input, const fs::path& output,
                              const ImageStampSpec& spec,
                              const std::string& password = std::string()) = 0;

    // 取某页"落在给定矩形内"的文字（字符中心落在框里才算）。
    // 预览里在页面上框一段文字，用它把原文带出来，改字时不用再手打一遍。
    // 框里没有文字返回空串，不算错误。
    virtual Result<std::string> textInRect(const fs::path& input, int page, const RectD& rect,
                                           const std::string& password = std::string()) = 0;
};

// 工厂：链接了 MuPDF 时返回 MuPDF 后端，否则返回 stub 后端（所有操作返回 BackendMissing）。
std::shared_ptr<IPdfBackend> makePdfBackend(const Config& config);

// 便于 CLI/UI 判断当前构建是否真的带上了 MuPDF
bool pdfBackendIsReal();

}  // namespace pw
