#include "jianxpdf/pdf_backend.hpp"
#include "jianxpdf/i18n.hpp"
#include "jianxpdf/path_util.hpp"

namespace pw {

namespace {

// 构建时没有 MuPDF 时使用。所有操作都返回明确的 BackendMissing，
// 让 UI / web 壳能把"没装依赖"和"文件坏了"区分开。
class StubDocument : public IPdfDocument {
public:
    explicit StubDocument(const fs::path& path) {
        info_.backendName = "stub";
        info_.title = fsUtf8(path.filename());
    }
    const DocumentInfo& info() const override { return info_; }
    Status pageInfo(int, PageInfo*) const override {
        return Status::error(ErrorCode::BackendMissing, pw::i18n::t("未启用 MuPDF，无法读取页面信息"));
    }
    Status pageText(int, std::string*) const override {
        return Status::error(ErrorCode::BackendMissing, pw::i18n::t("未启用 MuPDF，无法提取文字"));
    }
    Status pageTextLayout(int, std::vector<TextChar>*) const override {
        return Status::error(ErrorCode::BackendMissing, pw::i18n::t("未启用 MuPDF，无法提取文字"));
    }
    Status renderPage(int, float, RasterImage*) const override {
        return Status::error(ErrorCode::BackendMissing, pw::i18n::t("未启用 MuPDF，无法渲染页面"));
    }

private:
    DocumentInfo info_;
};

class StubBackend : public IPdfBackend {
public:
    std::string name() const override { return "stub"; }
    bool available() const override { return false; }
    std::string unavailableReason() const override {
        return pw::i18n::t("构建时未启用 MuPDF（CMake 选项 JIANXPDF_WITH_MUPDF=OFF 或未找到 SDK）");
    }

    Result<std::shared_ptr<IPdfDocument>> open(const fs::path& path,
                                               const std::string& /*password*/) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason() + pw::i18n::t("；open=") + fsUtf8(path));
    }
    Status merge(const std::vector<fs::path>&, const fs::path&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status split(const fs::path&, const fs::path&, int, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status extract(const fs::path&, const fs::path&, const std::vector<int>&,
                   const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status watermark(const fs::path&, const fs::path&, const std::string&, float,
                     const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status imageWatermark(const fs::path&, const fs::path&, const fs::path&, float, float, bool,
                          const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status assemble(const std::vector<PageRef>&, const fs::path&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status imagesToPdf(const std::vector<ImagePage>&, const fs::path&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Result<DocumentMetadata> metadata(const fs::path&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status setMetadata(const fs::path&, const fs::path&, const DocumentMetadata&,
                       const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status encrypt(const fs::path&, const fs::path&, const std::string&, const std::string&, int,
                   const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status decrypt(const fs::path&, const fs::path&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status compress(const fs::path&, const fs::path&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }

    Status ocr(const fs::path&, const fs::path&, const fs::path&, const std::string&, bool, bool,
               const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }

    // ---- 编辑与批注类：stub 一律 BackendMissing ----
    Status annotate(const fs::path&, const fs::path&, const std::vector<AnnotSpec>&,
                    const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status addLink(const fs::path&, const fs::path&, const LinkSpec&,
                   const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Result<std::vector<AnnotInfo>> listAnnotations(const fs::path&, int,
                                                   const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status updateAnnotations(const fs::path&, const fs::path&, const std::vector<AnnotEdit>&,
                             const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status deleteAnnotations(const fs::path&, const fs::path&, const std::vector<int>&,
                             const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Result<std::vector<FormField>> formFields(const fs::path&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status fillForm(const fs::path&, const fs::path&, const std::vector<FieldValue>&,
                    const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status createForm(const fs::path&, const fs::path&, const std::vector<FieldSpec>&,
                      const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Result<std::vector<TextHit>> findText(const fs::path&, const std::string&, int,
                                          const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status replaceText(const fs::path&, const fs::path&, const std::string&, const std::string&,
                       const ReplaceOptions&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status replaceImage(const fs::path&, const fs::path&, int, const RectD&, const fs::path&,
                        const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status redactSensitive(const fs::path&, const fs::path&, const RedactOptions&,
                           const std::string&, RedactReport*) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status replaceTextAt(const fs::path&, const fs::path&, int, const RectD&, const std::string&,
                         const ReplaceOptions&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status addTextAt(const fs::path&, const fs::path&, int, const RectD&, const std::string&,
                     const ReplaceOptions&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Result<std::vector<OutlineItem>> outline(const fs::path&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status setOutline(const fs::path&, const fs::path&, const std::vector<OutlineItem>&,
                      const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Result<std::string> textInRect(const fs::path&, int, const RectD&, const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
    Status stampImage(const fs::path&, const fs::path&, const ImageStampSpec&,
                      const std::string&) override {
        return Status::error(ErrorCode::BackendMissing, unavailableReason());
    }
};

}  // namespace

std::shared_ptr<IPdfBackend> makeStubBackend() {
    return std::make_shared<StubBackend>();
}

}  // namespace pw
