#include "SplitDialog.h"
#include "I18nUi.h"

#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include "DialogCommon.h"
#include "jianxpdf/path_util.hpp"

SplitDialog::SplitDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                         QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source) {
    setWindowTitle(TR("拆分 PDF — %1").arg(QFileInfo(source_).fileName()));
    resize(560, 320);

    auto* root = new QVBoxLayout(this);
    root->addWidget(new QLabel(TR("按固定页数把 PDF 拆成多个文件，源文件不改动。"), this));

    auto* form = new QFormLayout();
    pagesPerFile_ = new QSpinBox(this);
    pagesPerFile_->setObjectName(QStringLiteral("splitPagesPerFile"));
    pagesPerFile_->setRange(1, 100000);
    pagesPerFile_->setValue(20);
    form->addRow(TR("每个文件包含多少页："), pagesPerFile_);

    auto* outRow = new QHBoxLayout();
    outDir_ = new QLineEdit(this);
    outDir_->setObjectName(QStringLiteral("splitOutDir"));
    outDir_->setText(QFileInfo(source_).absolutePath());
    auto* browseBtn = new QPushButton(TR("浏览…"), this);
    outRow->addWidget(outDir_, 1);
    outRow->addWidget(browseBtn);
    form->addRow(TR("输出目录"), outRow);
    root->addLayout(form);

    summary_ = new QLabel(TR("输出文件名由源文件名加序号生成，不会覆盖源文件。"), this);
    summary_->setWordWrap(true);
    root->addWidget(summary_);
    root->addStretch(1);

    // ---- 进度 / 结果：整行加粗，成功蓝 / 失败红 / 跳过绿 ----
    progress_ = new QProgressBar(this);
    progress_->setObjectName(QStringLiteral("splitProgress"));
    progress_->setRange(0, 100);
    progress_->setValue(0);
    root->addWidget(progress_);

    status_ = new QLabel(TR("就绪"), this);
    status_->setObjectName(QStringLiteral("splitStatus"));
    root->addWidget(status_);

    auto* btnRow = new QHBoxLayout();
    startBtn_ = new QPushButton(TR("开始拆分"), this);
    startBtn_->setObjectName(QStringLiteral("splitStartButton"));
    startBtn_->setDefault(true);
    btnRow->addStretch(1);
    btnRow->addWidget(startBtn_);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(browseBtn, &QPushButton::clicked, this, &SplitDialog::pickOutputDir);
    connect(startBtn_, &QPushButton::clicked, this, &SplitDialog::startSplit);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

void SplitDialog::pickOutputDir() {
    if (busy_) return;
    const QString dir = QFileDialog::getExistingDirectory(this, TR("拆分输出目录"), outDir_->text());
    if (!dir.isEmpty()) outDir_->setText(dir);
}

void SplitDialog::setBusy(bool busy) {
    busy_ = busy;
    pagesPerFile_->setEnabled(!busy);
    outDir_->setEnabled(!busy);
    startBtn_->setEnabled(!busy);
}

void SplitDialog::startSplit() {
    if (busy_) return;
    const QString dir = outDir_->text().trimmed();
    if (dir.isEmpty()) {
        QMessageBox::information(this, TR("需要输出目录"), TR("请先选择拆分输出目录"));
        return;
    }
    if (!QDir().mkpath(dir)) {
        QMessageBox::warning(this, TR("拆分失败"), TR("输出目录创建失败: ") + dir);
        return;
    }
    if (backend_ == nullptr) {
        QMessageBox::warning(this, TR("拆分失败"), TR("PDF 后端不可用"));
        return;
    }

    const int pagesPerFile = pagesPerFile_->value();
    auto backend = backend_;
    const auto srcPath = pw::fsPath(source_.toUtf8().toStdString());
    const auto dirPath = pw::fsPath(dir.toUtf8().toStdString());

    setBusy(true);
    runWithProgress(
        this, progress_, status_, TR("拆分中…"),
        [backend, srcPath, dirPath, pagesPerFile] {
            return backend->split(srcPath, dirPath, pagesPerFile);
        },
        [this, dir, pagesPerFile](const pw::Status& st) {
            setBusy(false);
            if (!st.ok()) {
                status_->setText(resultSummaryHtml(0, 1, 0));
                QMessageBox::warning(this, TR("拆分失败"), QString::fromStdString(st.toString()));
                emit logMessage(TR("拆分失败: ") + QString::fromStdString(st.toString()));
                return;
            }
            status_->setText(resultSummaryHtml(1, 0, 0));
            emit logMessage(TR("已拆分 %1（每 %2 页一个文件）-> %3")
                                .arg(QFileInfo(source_).fileName())
                                .arg(pagesPerFile)
                                .arg(dir));
        });
}
