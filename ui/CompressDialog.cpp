#include "CompressDialog.h"
#include "I18nUi.h"

#include <filesystem>

#include <QApplication>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

#include "DialogCommon.h"
#include "jianxpdf/path_util.hpp"

CompressDialog::CompressDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                               QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source) {
    setWindowTitle(TR("压缩 — %1").arg(QFileInfo(source_).fileName()));
    resize(520, 220);

    auto* root = new QVBoxLayout(this);
    root->addWidget(new QLabel(TR("做三件事：字体子集化、流压缩、垃圾对象回收。"), this));
    root->addWidget(new QLabel(TR("页面内容与像素不变，只去掉没人引用的对象与重复资源。"), this));

    const qint64 bytes = QFileInfo(source_).size();
    sizeLabel_ = new QLabel(TR("源文件大小：%1 KB").arg(bytes / 1024), this);
    root->addWidget(sizeLabel_);

    progress_ = new QProgressBar(this);
    progress_->setObjectName(QStringLiteral("compressProgress"));
    progress_->setRange(0, 100);
    progress_->setValue(0);
    root->addWidget(progress_);

    status_ = new QLabel(TR("就绪"), this);
    status_->setObjectName(QStringLiteral("compressStatus"));
    root->addWidget(status_);
    root->addStretch(1);

    auto* btnRow = new QHBoxLayout();
    compressBtn_ = new QPushButton(TR("压缩并另存为…"), this);
    compressBtn_->setObjectName(QStringLiteral("compressButton"));
    btnRow->addStretch(1);
    btnRow->addWidget(compressBtn_);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(compressBtn_, &QPushButton::clicked, this, &CompressDialog::compressPdf);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

void CompressDialog::setBusy(bool busy) {
    busy_ = busy;
    compressBtn_->setEnabled(!busy);
}

void CompressDialog::compressPdf() {
    if (busy_) return;
    const QString out = QFileDialog::getSaveFileName(this, TR("压缩输出"),
                                                     suggestPdfOutput(source_, TR("_压缩")),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    auto backend = backend_;
    const auto srcPath = pw::fsPath(source_.toUtf8().toStdString());
    const auto outPath = pw::fsPath(out.toUtf8().toStdString());

    setBusy(true);
    runWithProgress(
        this, progress_, status_, TR("压缩中…"),
        [backend, srcPath, outPath] { return backend->compress(srcPath, outPath); },
        [this, out](const pw::Status& st) {
            setBusy(false);
            if (!st.ok()) {
                status_->setText(resultSummaryHtml(0, 1, 0));
                QMessageBox::warning(this, TR("压缩失败"), QString::fromStdString(st.toString()));
                emit logMessage(TR("压缩失败: ") + QString::fromStdString(st.toString()));
                return;
            }
            const qint64 before = QFileInfo(source_).size();
            const qint64 after = QFileInfo(out).size();
            sizeLabel_->setText(TR("源文件 %1 KB → 输出 %2 KB").arg(before / 1024).arg(after / 1024));
            status_->setText(resultSummaryHtml(1, 0, 0));
            emit logMessage(TR("已压缩 -> %1（%2 KB → %3 KB）")
                                .arg(out)
                                .arg(before / 1024)
                                .arg(after / 1024));
        });
}
