#include "ExtractDialog.h"
#include "I18nUi.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

#include "DialogCommon.h"
#include "jianxpdf/page_selection.hpp"

#include <filesystem>
#include "jianxpdf/path_util.hpp"

ExtractDialog::ExtractDialog(std::shared_ptr<pw::IPdfBackend> backend, const QStringList& candidates,
                             const QString& current, QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)) {
    setWindowTitle(TR("抽取页面 — 选源文件与页码范围"));
    resize(560, 320);

    auto* root = new QVBoxLayout(this);

    auto* srcRow = new QHBoxLayout();
    srcRow->addWidget(new QLabel(TR("源 PDF"), this));
    source_ = new QComboBox(this);
    source_->setObjectName(QStringLiteral("sourceCombo"));
    source_->setMinimumWidth(320);
    for (const auto& path : candidates) {
        if (path.isEmpty()) continue;
        source_->addItem(QFileInfo(path).fileName(), path);
    }
    if (!current.isEmpty() && source_->findData(current) < 0) {
        source_->addItem(QFileInfo(current).fileName(), current);
    }
    if (source_->findData(current) >= 0) source_->setCurrentIndex(source_->findData(current));
    auto* browseSrc = new QPushButton(TR("浏览…"), this);
    srcRow->addWidget(source_, 1);
    srcRow->addWidget(browseSrc);
    root->addLayout(srcRow);

    auto* specRow = new QHBoxLayout();
    specRow->addWidget(new QLabel(TR("页码范围"), this));
    spec_ = new QLineEdit(this);
    spec_->setObjectName(QStringLiteral("specEdit"));
    spec_->setPlaceholderText(TR("如 1-3,5 或 1,3,5-8；中文逗号也认"));
    auto* allBtn = new QPushButton(TR("全部页"), this);
    specRow->addWidget(spec_, 1);
    specRow->addWidget(allBtn);
    root->addLayout(specRow);

    hint_ = new QLabel(TR("正在读取页数…"), this);
    hint_->setObjectName(QStringLiteral("hintLabel"));
    hint_->setWordWrap(true);
    root->addWidget(hint_);

    auto* outRow = new QHBoxLayout();
    outRow->addWidget(new QLabel(TR("输出文件"), this));
    output_ = new QLineEdit(this);
    auto* browseOut = new QPushButton(TR("浏览…"), this);
    outRow->addWidget(output_, 1);
    outRow->addWidget(browseOut);
    root->addLayout(outRow);

    root->addStretch(1);

    progress_ = new QProgressBar(this);
    progress_->setObjectName(QStringLiteral("extractProgress"));
    progress_->setRange(0, 100);
    progress_->setValue(0);
    root->addWidget(progress_);

    status_ = new QLabel(TR("就绪"), this);
    status_->setObjectName(QStringLiteral("extractStatus"));
    root->addWidget(status_);

    auto* actionRow = new QHBoxLayout();
    extractBtn_ = new QPushButton(TR("抽取"), this);
    extractBtn_->setObjectName(QStringLiteral("extractStartButton"));
    extractBtn_->setDefault(true);
    actionRow->addStretch(1);
    actionRow->addWidget(extractBtn_);
    root->addLayout(actionRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(browseSrc, &QPushButton::clicked, this, &ExtractDialog::browseSource);
    connect(browseOut, &QPushButton::clicked, this, &ExtractDialog::browseOutput);
    connect(allBtn, &QPushButton::clicked, this, &ExtractDialog::selectAllPages);
    connect(spec_, &QLineEdit::textChanged, this, &ExtractDialog::revalidate);
    connect(source_, &QComboBox::currentIndexChanged, this, [this] {
        output_->setText(suggestOutput());
        reloadPageCount();
    });
    connect(extractBtn_, &QPushButton::clicked, this, &ExtractDialog::startExtract);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);

    output_->setText(suggestOutput());
    reloadPageCount();
}

void ExtractDialog::reloadPageCount() {
    pageCount_ = 0;
    const QString path = sourcePath();
    if (path.isEmpty()) {
        hint_->setText(TR("没有可用的源 PDF"));
        specValid_ = false;
        return;
    }
    auto opened = backend_->open(pw::fsPath(path.toUtf8().toStdString()), std::string());
    if (!opened.ok()) {
        pages_.clear();
        hint_->setText(TR("打不开该文件: ") + QString::fromStdString(opened.message()));
        specValid_ = false;
        return;   // 不要 revalidate，否则会把"打不开"的原因覆盖掉
    }
    pageCount_ = opened.value()->info().pageCount;
    revalidate();
}

void ExtractDialog::revalidate() {
    const QString text = spec_->text().trimmed();
    if (text.isEmpty()) {
        pages_.clear();
        hint_->setText(pageCount_ > 0 ? TR("共 %1 页，填页码范围后抽取").arg(pageCount_)
                                      : TR("填页码范围"));
        specValid_ = false;
        return;
    }
    if (pageCount_ <= 0) {
        // 页数读不到（路径不可用或加密未解密）时，宁可判无效，也不放行荒唐范围
        pages_.clear();
        hint_->setText(TR("页码范围无效：读不到页数（文件打不开或已加密，先解密再抽取）"));
        specValid_ = false;
        return;
    }
    auto pages = pw::parsePageSpec(text.toStdString(), pageCount_);
    if (!pages.ok()) {
        pages_.clear();
        hint_->setText(TR("页码范围无效：") + QString::fromStdString(pages.message()));
        specValid_ = false;
        return;
    }
    pages_ = pages.value();
    specValid_ = true;
    hint_->setText(TR("共 %1 页，将抽取 %2 页（%3）")
                       .arg(pageCount_)
                       .arg(pages_.size())
                       .arg(QString::fromStdString(pw::formatPageSpec(pages_))));
}

void ExtractDialog::selectAllPages() {
    if (pageCount_ <= 0) {
        hint_->setText(TR("还没读到页数，稍等或换个文件"));
        return;
    }
    spec_->setText(QStringLiteral("1-%1").arg(pageCount_));
}

void ExtractDialog::browseSource() {
    const QString file = QFileDialog::getOpenFileName(this, TR("选择源 PDF"), QString(),
                                                      QStringLiteral("PDF (*.pdf)"));
    if (file.isEmpty()) return;
    const QString abs = QFileInfo(file).absoluteFilePath();
    if (source_->findData(abs) < 0) source_->addItem(QFileInfo(abs).fileName(), abs);
    source_->setCurrentIndex(source_->findData(abs));
    output_->setText(suggestOutput());
    reloadPageCount();
}

void ExtractDialog::browseOutput() {
    const QString suggested = output_->text().trimmed().isEmpty() ? suggestOutput() : output_->text();
    const QString out = QFileDialog::getSaveFileName(this, TR("抽取输出文件"), suggested,
                                                     QStringLiteral("PDF (*.pdf)"));
    if (!out.isEmpty()) output_->setText(out);
}

QString ExtractDialog::suggestOutput() const {
    const QString path = sourcePath();
    if (path.isEmpty()) return QString();
    const QFileInfo fi(path);
    return fi.absolutePath() + QLatin1Char('/') + fi.completeBaseName() + TR("_抽页.pdf");
}

void ExtractDialog::setBusy(bool busy) {
    busy_ = busy;
    source_->setEnabled(!busy);
    spec_->setEnabled(!busy);
    output_->setEnabled(!busy);
    extractBtn_->setEnabled(!busy);
}

void ExtractDialog::startExtract() {
    if (busy_) return;
    if (!specValid_) {
        hint_->setText(TR("页码范围无效，先改对再抽取"));
        return;
    }
    if (output_->text().trimmed().isEmpty()) {
        hint_->setText(TR("请先指定输出文件"));
        return;
    }
    if (backend_ == nullptr) {
        QMessageBox::warning(this, TR("抽取失败"), TR("PDF 后端不可用"));
        return;
    }

    const QString src = sourcePath();
    const QString out = outputPath();
    const std::vector<int> picked = pages_;
    auto backend = backend_;
    const auto srcPath = pw::fsPath(src.toUtf8().toStdString());
    const auto outPath = pw::fsPath(out.toUtf8().toStdString());

    setBusy(true);
    runWithProgress(
        this, progress_, status_, TR("抽取中…"),
        [backend, srcPath, outPath, picked] { return backend->extract(srcPath, outPath, picked); },
        [this, picked, out](const pw::Status& st) {
            setBusy(false);
            if (!st.ok()) {
                status_->setText(resultSummaryHtml(0, 1, 0));
                QMessageBox::warning(this, TR("抽取失败"), QString::fromStdString(st.toString()));
                emit logMessage(TR("抽取失败: ") + QString::fromStdString(st.toString()));
                return;
            }
            status_->setText(resultSummaryHtml(1, 0, 0));
            emit logMessage(TR("已抽取 %1 页（%2）-> %3")
                                .arg(picked.size())
                                .arg(QString::fromStdString(pw::formatPageSpec(picked)))
                                .arg(out));
        });
}

QString ExtractDialog::sourcePath() const {
    return source_->currentData().toString();
}

QString ExtractDialog::spec() const {
    return spec_->text().trimmed();
}

QString ExtractDialog::outputPath() const {
    return output_->text().trimmed();
}
