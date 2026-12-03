#include "ConvertDialog.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include "DropListWidget.h"
#include "DialogCommon.h"
#include "I18nUi.h"
#include "jianxpdf/job.hpp"
#include "jianxpdf/path_util.hpp"

namespace {

// 轮询间隔：进度条 100ms 量级的刷新人眼就够顺，没必要让 core 为界面多开一路回调
constexpr int kPollIntervalMs = 120;

QString extOf(const QString& path) {
    return QFileInfo(path).suffix().toLower();
}

}  // namespace

ConvertDialog::ConvertDialog(const QStringList& files, std::shared_ptr<pw::JobQueue> jobs,
                             QWidget* parent)
    : QDialog(parent), jobs_(std::move(jobs)) {
    setWindowTitle(TR("开始转换 — 选择目标格式"));
    resize(620, 520);

    auto* root = new QVBoxLayout(this);

    // 没装/没配 LibreOffice 时，Word → PDF 这条路走不通。先在最上面说清楚，
    // 别等用户点“开始转换”才看到一堆失败任务。
    const bool officeOk = (jobs_ == nullptr || jobs_->officeAvailable());
    officeNotice_ = new QLabel(this);
    officeNotice_->setObjectName(QStringLiteral("convertOfficeNotice"));
    officeNotice_->setWordWrap(true);
    if (!officeOk) {
        officeNotice_->setText(TR("没有 LibreOffice：Word/文档 转 PDF 不可用（PDF 转 Word 仍可用）。"));
        officeNotice_->setStyleSheet(QStringLiteral("color:#C62828;"));
    } else {
        officeNotice_->hide();
    }
    root->addWidget(officeNotice_);

    countLabel_ = new QLabel(this);
    countLabel_->setObjectName(QStringLiteral("countLabel"));
    root->addWidget(countLabel_);

    // ---- 文件列表 + 右侧管理按钮（列表本身接受从资源管理器拖入）----
    auto* listRow = new QHBoxLayout();
    auto* dropList = new DropListWidget(this);
    dropList->setObjectName(QStringLiteral("convertFileList"));
    dropList->setExtensions(supportedExtensions());
    dropList->setSelectionMode(QAbstractItemView::ExtendedSelection);
    dropList->setMinimumHeight(160);
    fileList_ = dropList;
    for (const auto& f : files) {
        const QString absolute = QFileInfo(f).absoluteFilePath();
        auto* item = new QListWidgetItem(QFileInfo(absolute).fileName(), fileList_);
        item->setData(Qt::UserRole, absolute);
        item->setToolTip(absolute);
    }
    listRow->addWidget(fileList_, 1);

    listButtons_ = new QWidget(this);
    auto* btnCol = new QVBoxLayout(listButtons_);
    btnCol->setContentsMargins(0, 0, 0, 0);
    auto* addBtn = new QPushButton(TR("添加文件…"), listButtons_);
    auto* removeBtn = new QPushButton(TR("移除选中"), listButtons_);
    auto* clearBtn = new QPushButton(TR("清空列表"), listButtons_);
    btnCol->addWidget(addBtn);
    btnCol->addWidget(removeBtn);
    btnCol->addWidget(clearBtn);
    btnCol->addStretch(1);
    listRow->addWidget(listButtons_);
    root->addLayout(listRow, 1);

    auto* hint = new QLabel(TR("可直接把文件拖进列表添加"), this);
    hint->setStyleSheet(QStringLiteral("color:#666;"));
    root->addWidget(hint);

    auto* fmtRow = new QHBoxLayout();
    fmtRow->addWidget(new QLabel(TR("目标格式"), this));
    target_ = new QComboBox(this);
    target_->setObjectName(QStringLiteral("formatCombo"));
    target_->addItem(TR("pdf — Word/文档 转 PDF（LibreOffice，保版式）"), QStringLiteral("pdf"));
    target_->addItem(TR("docx — PDF 转 Word（提取文字重排，版式有损）"), QStringLiteral("docx"));
    if (!officeOk) {
        target_->setItemText(0, TR("pdf — Word/文档 转 PDF（需要 LibreOffice，当前不可用）"));
    }
    // 默认方向统一为 PDF -> Word：多数用户是拿现成 PDF 要可编辑的 Word
    target_->setCurrentIndex(1);
    fmtRow->addWidget(target_, 1);
    root->addLayout(fmtRow);

    auto* outRow = new QHBoxLayout();
    outRow->addWidget(new QLabel(TR("输出目录"), this));
    outDir_ = new QLineEdit(this);
    outDir_->setObjectName(QStringLiteral("convertOutDir"));
    outDir_->setPlaceholderText(TR("留空 = 与源文件同目录"));
    auto* browseBtn = new QPushButton(TR("浏览…"), this);
    outRow->addWidget(outDir_, 1);
    outRow->addWidget(browseBtn);
    root->addLayout(outRow);

    auto* pwdRow = new QHBoxLayout();
    pwdRow->addWidget(new QLabel(TR("PDF 密码"), this));
    password_ = new QLineEdit(this);
    password_->setObjectName(QStringLiteral("passwordEdit"));
    password_->setEchoMode(QLineEdit::Password);
    password_->setPlaceholderText(TR("加密 PDF 才需要填"));
    pwdRow->addWidget(password_, 1);
    root->addLayout(pwdRow);

    summary_ = new QLabel(this);
    summary_->setObjectName(QStringLiteral("summaryLabel"));
    summary_->setWordWrap(true);
    root->addWidget(summary_);

    // ---- 转换进度：进度条 + 一行状态（正在处理第几个 / 结束统计）----
    progress_ = new QProgressBar(this);
    progress_->setObjectName(QStringLiteral("convertProgress"));
    progress_->setRange(0, 100);
    progress_->setValue(0);
    root->addWidget(progress_);

    status_ = new QLabel(TR("就绪"), this);
    status_->setObjectName(QStringLiteral("convertStatus"));
    root->addWidget(status_);

    // ---- 开始 / 取消 / 关闭 ----
    auto* btnRow = new QHBoxLayout();
    startBtn_ = new QPushButton(TR("开始转换"), this);
    startBtn_->setObjectName(QStringLiteral("convertStartButton"));
    startBtn_->setDefault(true);
    cancelBtn_ = new QPushButton(TR("取消"), this);
    cancelBtn_->setObjectName(QStringLiteral("convertCancelButton"));
    cancelBtn_->setEnabled(false);
    btnRow->addWidget(startBtn_);
    btnRow->addWidget(cancelBtn_);
    btnRow->addStretch(1);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(addBtn, &QPushButton::clicked, this, &ConvertDialog::pickFiles);
    connect(removeBtn, &QPushButton::clicked, this, &ConvertDialog::removeSelected);
    connect(clearBtn, &QPushButton::clicked, this, &ConvertDialog::clearFiles);
    connect(dropList, &DropListWidget::filesDropped, this, &ConvertDialog::addPaths);
    connect(browseBtn, &QPushButton::clicked, this, &ConvertDialog::pickOutputDir);
    connect(target_, &QComboBox::currentIndexChanged, this, &ConvertDialog::refreshSummary);
    connect(startBtn_, &QPushButton::clicked, this, &ConvertDialog::startConversion);
    connect(cancelBtn_, &QPushButton::clicked, this, &ConvertDialog::cancelPending);
    connect(box, &QDialogButtonBox::rejected, this, [this] { reject(); });

    poll_ = new QTimer(this);
    poll_->setInterval(kPollIntervalMs);
    connect(poll_, &QTimer::timeout, this, &ConvertDialog::pollJobs);

    // 没有任务队列（冒烟测试里可以不传）就只当参数窗口用，不给点「开始转换」
    if (jobs_ == nullptr) {
        startBtn_->setEnabled(false);
        status_->setText(TR("转换队列不可用"));
    }

    refreshSummary();
}

QStringList ConvertDialog::supportedExtensions() {
    // 与主界面「添加文件…」、批量转换共用一份清单；拖入时不在这张表里的文件一律忽略
    return convertibleExtensions();
}

void ConvertDialog::pickFiles() {
    const QStringList known = files();
    const QString startDir = known.isEmpty() ? QString() : QFileInfo(known.first()).absolutePath();
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, TR("添加文件…"), startDir, convertibleFileFilter());
    addPaths(paths);
}

void ConvertDialog::addPaths(const QStringList& paths) {
    if (running_ || fileList_ == nullptr || paths.isEmpty()) return;

    const QStringList exts = supportedExtensions();
    const QStringList known = files();
    for (const QString& raw : paths) {
        if (raw.trimmed().isEmpty()) continue;
        const QString absolute = QFileInfo(raw).absoluteFilePath();
        if (!exts.contains(extOf(absolute))) continue;   // 不支持的格式直接忽略
        if (known.contains(absolute)) continue;          // 同一个文件拖第二次没有意义
        auto* item = new QListWidgetItem(QFileInfo(absolute).fileName(), fileList_);
        item->setData(Qt::UserRole, absolute);
        item->setToolTip(absolute);
    }
    // 计数和"哪些会被跳过"都跟着列表走，拖入之后立刻重算
    refreshSummary();
}

void ConvertDialog::removeSelected() {
    if (running_) return;
    const auto selected = fileList_->selectedItems();
    for (auto* item : selected) delete item;
    refreshSummary();
}

void ConvertDialog::clearFiles() {
    if (running_) return;
    fileList_->clear();
    refreshSummary();
}

void ConvertDialog::refreshSummary() {
    if (countLabel_ != nullptr && fileList_ != nullptr) {
        countLabel_->setText(TR("待转换文件（%1 个）：").arg(fileList_->count()));
    }

    int pdf = 0;
    int other = 0;
    for (const auto& f : files()) {
        if (extOf(f) == QStringLiteral("pdf")) {
            ++pdf;
        } else {
            ++other;
        }
    }
    const bool toPdf = target_ == nullptr || target_->currentData().toString() == QStringLiteral("pdf");
    QString text = TR("其中 PDF %1 个、其他文档 %2 个。").arg(pdf).arg(other);
    if (toPdf && pdf > 0) text += TR(" 转 pdf 时这 %1 个 PDF 会被跳过（它们已经是 PDF）。").arg(pdf);
    if (!toPdf && other > 0) text += TR(" 只有 PDF 能转 docx，这 %1 个非 PDF 文件会被跳过。").arg(other);
    if (summary_ != nullptr) summary_->setText(text);
}

void ConvertDialog::pickOutputDir() {
    const QString dir = QFileDialog::getExistingDirectory(this, TR("选择输出目录"),
                                                          outDir_->text());
    if (!dir.isEmpty()) outDir_->setText(dir);
}

void ConvertDialog::startConversion() {
    if (running_) return;
    if (jobs_ == nullptr) {
        QMessageBox::warning(this, windowTitle(), TR("转换队列不可用"));
        return;
    }
    if (fileList_->count() == 0) {
        QMessageBox::information(this, windowTitle(),
                                 TR("没有可转换的文件：先在待处理文件里添加文件"));
        return;
    }

    const QString dir = outputDir();
    if (!dir.isEmpty() && !QDir().mkpath(dir)) {
        QMessageBox::warning(this, windowTitle(), TR("输出目录创建失败: ") + dir);
        return;
    }

    const QString fmt = target();
    const QString pwd = pdfPassword();

    // 目标 PDF 必须有 LibreOffice：直接报错，不提交注定失败的任务
    if (fmt == QStringLiteral("pdf") && !jobs_->officeAvailable()) {
        QMessageBox::critical(
            this, TR("没有 LibreOffice"),
            TR("没有 LibreOffice，Word/文档 转 PDF 无法进行。\n\n"
               "请先安装 LibreOffice；已安装的话，在 JianxPdf.ini 里加一行 "
               "libre_office=<soffice.exe 或 LibreOffice 目录>，"
               "或设置环境变量 PW_LIBREOFFICE_PATH。\n\n"
               "PDF 转 Word 不需要 LibreOffice，把目标格式改成 docx 即可继续。"));
        return;
    }

    jobPct_.clear();
    skipped_ = 0;
    okCount_ = 0;
    failCount_ = 0;
    cancelCount_ = 0;

    // 方向不匹配的文件不提交：core 里 toPdf 会直接拒绝"源文件已经是 PDF"，
    // 界面上提前挡掉，免得进度条里塞进一批必然失败的任务。
    for (const QString& f : files()) {
        const bool isPdf = (extOf(f) == QStringLiteral("pdf"));
        if (fmt == QStringLiteral("pdf") && isPdf) {
            ++skipped_;
            continue;
        }
        if (fmt == QStringLiteral("docx") && !isPdf) {
            ++skipped_;
            continue;
        }

        std::filesystem::path out;
        if (!dir.isEmpty()) {
            // 输出名用 QString 拼好再走 fsPath（UTF-8 -> 宽字符），中文主名不会被代码页毁掉
            const QString outName = QFileInfo(f).completeBaseName() + QLatin1Char('.') + fmt;
            out = pw::fsPath(QDir(dir).filePath(outName).toUtf8().toStdString());
        }
        const int id = jobs_->enqueue(pw::fsPath(f.toUtf8().toStdString()), out,
                                      fmt.toStdString(), pwd.toStdString());
        jobPct_.insert(id, 0);
    }

    if (jobPct_.isEmpty()) {
        status_->setText(TR("没有可转换的文件：目标格式与文件类型不匹配"));
        return;
    }

    progress_->setValue(0);
    status_->setText(QStringLiteral("<b>%1</b>").arg(TR("处理中… %1/%2").arg(0).arg(jobPct_.size())));
    setBusy(true);
    poll_->start();
}

void ConvertDialog::cancelPending() {
    if (!running_ || jobs_ == nullptr) return;
    // core 只取消还在排队的任务；已经开始的（LibreOffice 子进程）会跑完，
    // 所以这里不关窗，继续轮询到它们全部落定。
    for (auto it = jobPct_.cbegin(); it != jobPct_.cend(); ++it) jobs_->cancel(it.key());
    cancelBtn_->setEnabled(false);
    status_->setText(TR("正在取消…（已开始的任务会跑完）"));
}

void ConvertDialog::pollJobs() {
    if (!running_ || jobs_ == nullptr || jobPct_.isEmpty()) return;

    const std::vector<pw::JobInfo> snapshot = jobs_->snapshot();
    int ok = 0;
    int fail = 0;
    int cancelled = 0;
    int settled = 0;
    int sum = 0;

    for (const auto& info : snapshot) {
        if (!jobPct_.contains(info.id)) continue;

        int pct = info.progress;
        if (info.state == pw::JobState::Done) {
            pct = 100;
            ++ok;
            ++settled;
        } else if (info.state == pw::JobState::Failed) {
            pct = 100;   // 失败也算"这个文件处理完了"，进度条不能卡在中间
            ++fail;
            ++settled;
        } else if (info.state == pw::JobState::Cancelled) {
            pct = 100;
            ++cancelled;
            ++settled;
        }
        jobPct_[info.id] = pct;
        sum += pct;
    }

    okCount_ = ok;
    failCount_ = fail;
    cancelCount_ = cancelled;

    const int total = jobPct_.size();
    progress_->setValue(total > 0 ? sum / total : 0);
    if (settled < total) {
        status_->setText(QStringLiteral("<b>%1</b>").arg(TR("处理中… %1/%2").arg(settled).arg(total)));
    } else {
        finishRun();
    }
}

void ConvertDialog::finishRun() {
    poll_->stop();
    setBusy(false);
    progress_->setValue(100);

    // 用户取消过排队任务时，结论写"已取消"，被取消的算在"跳过"里；
    // 成功/失败/跳过分别由 resultSummaryHtml 上蓝/红/绿，整行加粗。
    const QString prefix = (cancelCount_ > 0) ? TR("已取消：") : QString();
    status_->setText(resultSummaryHtml(okCount_, failCount_, skipped_ + cancelCount_, prefix));
}

void ConvertDialog::setBusy(bool busy) {
    running_ = busy;
    fileList_->setEnabled(!busy);
    listButtons_->setEnabled(!busy);
    target_->setEnabled(!busy);
    outDir_->setEnabled(!busy);
    password_->setEnabled(!busy);
    startBtn_->setEnabled(!busy && jobs_ != nullptr);
    cancelBtn_->setEnabled(busy);
}

void ConvertDialog::reject() {
    if (running_) {
        status_->setText(TR("任务进行中：先点“取消”或等全部完成再关闭窗口"));
        return;
    }
    QDialog::reject();
}

QStringList ConvertDialog::files() const {
    QStringList out;
    for (int i = 0; i < fileList_->count(); ++i) {
        out << fileList_->item(i)->data(Qt::UserRole).toString();
    }
    return out;
}

QString ConvertDialog::target() const {
    return target_->currentData().toString();
}

QString ConvertDialog::outputDir() const {
    return outDir_->text().trimmed();
}

QString ConvertDialog::pdfPassword() const {
    return password_->text();
}
