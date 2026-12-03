#include "MergeDialog.h"
#include "I18nUi.h"

#include <filesystem>
#include <vector>

#include <QAbstractItemView>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

#include "DialogCommon.h"
#include "DropListWidget.h"
#include "jianxpdf/path_util.hpp"

namespace {
const char* kPathKey = "pdfPath";
}

MergeDialog::MergeDialog(const QStringList& candidates, std::shared_ptr<pw::IPdfBackend> backend,
                         QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)) {
    setWindowTitle(TR("合并 PDF — 选择要合并的文件"));
    resize(580, 500);

    auto* root = new QVBoxLayout(this);
    root->addWidget(new QLabel(TR("待合并的文件（按列表顺序拼接，越靠上越前；可拖入 PDF）："), this));

    // 支持把 PDF 从资源管理器直接拖进列表
    auto* dropList = new DropListWidget(this);
    dropList->setExtensions({QStringLiteral("pdf")});
    list_ = dropList;
    list_->setObjectName(QStringLiteral("mergeList"));
    list_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    root->addWidget(list_, 1);

    auto* fileButtons = new QWidget(this);
    auto* fileRow = new QHBoxLayout(fileButtons);
    fileRow->setContentsMargins(0, 0, 0, 0);
    auto* addBtn = new QPushButton(TR("添加 PDF…"), fileButtons);
    auto* removeBtn = new QPushButton(TR("移除选中"), fileButtons);
    auto* upBtn = new QPushButton(TR("上移"), fileButtons);
    auto* downBtn = new QPushButton(TR("下移"), fileButtons);
    fileRow->addWidget(addBtn);
    fileRow->addWidget(removeBtn);
    fileRow->addWidget(upBtn);
    fileRow->addWidget(downBtn);
    fileRow->addStretch(1);
    root->addWidget(fileButtons);
    fileButtons_ = fileButtons;

    auto* outRow = new QHBoxLayout();
    outRow->addWidget(new QLabel(TR("输出文件"), this));
    output_ = new QLineEdit(this);
    output_->setObjectName(QStringLiteral("mergeOutput"));
    auto* browseBtn = new QPushButton(TR("浏览…"), this);
    outRow->addWidget(output_, 1);
    outRow->addWidget(browseBtn);
    root->addLayout(outRow);

    summary_ = new QLabel(this);
    summary_->setObjectName(QStringLiteral("mergeSummary"));
    summary_->setText(TR("合并会把列表里的文件按顺序拼成一个 PDF，源文件不变。"));
    root->addWidget(summary_);

    // ---- 进度 / 结果：整行加粗，成功蓝 / 失败红 / 跳过绿 ----
    progress_ = new QProgressBar(this);
    progress_->setObjectName(QStringLiteral("mergeProgress"));
    progress_->setRange(0, 100);
    progress_->setValue(0);
    root->addWidget(progress_);

    status_ = new QLabel(TR("就绪"), this);
    status_->setObjectName(QStringLiteral("mergeStatus"));
    root->addWidget(status_);

    auto* btnRow = new QHBoxLayout();
    mergeBtn_ = new QPushButton(TR("开始合并"), this);
    mergeBtn_->setObjectName(QStringLiteral("mergeStartButton"));
    mergeBtn_->setDefault(true);
    btnRow->addStretch(1);
    btnRow->addWidget(mergeBtn_);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    for (const auto& path : candidates) appendFile(path);
    if (list_->count() > 0) output_->setText(suggestOutput());

    connect(addBtn, &QPushButton::clicked, this, &MergeDialog::addFiles);
    connect(dropList, &DropListWidget::filesDropped, this, [this](const QStringList& paths) {
        for (const auto& p : paths) appendFile(p);
        // 拖进来的第一个文件决定默认输出名
        if (output_->text().trimmed().isEmpty() && list_->count() > 0) output_->setText(suggestOutput());
    });
    connect(removeBtn, &QPushButton::clicked, this, &MergeDialog::removeSelected);
    connect(upBtn, &QPushButton::clicked, this, &MergeDialog::moveUp);
    connect(downBtn, &QPushButton::clicked, this, &MergeDialog::moveDown);
    connect(browseBtn, &QPushButton::clicked, this, &MergeDialog::pickOutput);
    connect(mergeBtn_, &QPushButton::clicked, this, &MergeDialog::startMerge);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

void MergeDialog::appendFile(const QString& path) {
    if (path.isEmpty()) return;
    const QString file = QFileInfo(path).absoluteFilePath();
    // 同一个文件重复添加没有意义，直接跳过
    for (int i = 0; i < list_->count(); ++i) {
        if (list_->item(i)->data(Qt::UserRole).toString() == file) return;
    }
    auto* item = new QListWidgetItem(QFileInfo(file).fileName(), list_);
    item->setData(Qt::UserRole, file);
    item->setToolTip(file);
}

void MergeDialog::addFiles() {
    if (busy_) return;
    const QString dir = list_->count() > 0
                            ? QFileInfo(list_->item(list_->count() - 1)->data(Qt::UserRole).toString()).absolutePath()
                            : QString();
    const QStringList picked = QFileDialog::getOpenFileNames(
        this, TR("添加要合并的 PDF"), dir, QStringLiteral("PDF (*.pdf)"));
    for (const auto& p : picked) appendFile(p);
    if (output_->text().trimmed().isEmpty() && list_->count() > 0) output_->setText(suggestOutput());
}

void MergeDialog::removeSelected() {
    if (busy_) return;
    for (auto* item : list_->selectedItems()) delete item;
}

void MergeDialog::moveUp() {
    if (busy_) return;
    auto* item = list_->currentItem();
    if (item == nullptr) return;
    const int row = list_->row(item);
    if (row <= 0) return;
    list_->takeItem(row);
    list_->insertItem(row - 1, item);
    list_->setCurrentItem(item);
}

void MergeDialog::moveDown() {
    if (busy_) return;
    auto* item = list_->currentItem();
    if (item == nullptr) return;
    const int row = list_->row(item);
    if (row < 0 || row >= list_->count() - 1) return;
    list_->takeItem(row);
    list_->insertItem(row + 1, item);
    list_->setCurrentItem(item);
}

void MergeDialog::pickOutput() {
    if (busy_) return;
    const QString suggested = output_->text().trimmed().isEmpty() ? suggestOutput() : output_->text();
    const QString out = QFileDialog::getSaveFileName(this, TR("合并输出文件"), suggested,
                                                     QStringLiteral("PDF (*.pdf)"));
    if (!out.isEmpty()) output_->setText(out);
}

void MergeDialog::setBusy(bool busy) {
    busy_ = busy;
    list_->setEnabled(!busy);
    fileButtons_->setEnabled(!busy);
    output_->setEnabled(!busy);
    mergeBtn_->setEnabled(!busy);
}

void MergeDialog::startMerge() {
    if (busy_) return;
    if (list_->count() < 2) {
        QMessageBox::information(this, TR("至少两个文件"), TR("合并至少需要 2 个 PDF 文件"));
        return;
    }
    if (output_->text().trimmed().isEmpty()) {
        QMessageBox::information(this, TR("需要输出路径"), TR("请先指定合并后的输出文件"));
        return;
    }
    if (backend_ == nullptr) {
        QMessageBox::warning(this, TR("合并失败"), TR("PDF 后端不可用"));
        return;
    }

    const QStringList inputs = files();
    const QString out = outputPath();

    std::vector<std::filesystem::path> paths;
    paths.reserve(static_cast<std::size_t>(inputs.size()));
    for (const auto& f : inputs) paths.emplace_back(pw::fsPath(f.toUtf8().toStdString()));

    auto backend = backend_;
    const std::filesystem::path outPath = pw::fsPath(out.toUtf8().toStdString());
    const int count = inputs.size();

    setBusy(true);
    runWithProgress(
        this, progress_, status_, TR("合并中…"),
        [backend, paths, outPath] { return backend->merge(paths, outPath); },
        [this, out, count](const pw::Status& st) {
            setBusy(false);
            if (!st.ok()) {
                status_->setText(resultSummaryHtml(0, 1, 0));
                QMessageBox::warning(this, TR("合并失败"), QString::fromStdString(st.toString()));
                emit logMessage(TR("合并失败: ") + QString::fromStdString(st.toString()));
                return;
            }
            status_->setText(resultSummaryHtml(1, 0, 0));
            emit logMessage(TR("已合并 %1 个 PDF -> %2").arg(count).arg(out));
        });
}

QString MergeDialog::suggestOutput() const {
    if (list_->count() == 0) return QString();
    const QFileInfo first(list_->item(0)->data(Qt::UserRole).toString());
    QString base = first.absolutePath() + QLatin1Char('/') + first.completeBaseName();
    if (list_->count() > 1) base += TR("_等%1个").arg(list_->count());
    return base + TR("_合并.pdf");
}

QStringList MergeDialog::files() const {
    QStringList out;
    for (int i = 0; i < list_->count(); ++i) out << list_->item(i)->data(Qt::UserRole).toString();
    return out;
}

QString MergeDialog::outputPath() const {
    return output_->text().trimmed();
}
