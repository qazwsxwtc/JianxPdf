#include "MainWindow.h"
#include "I18nUi.h"

#include <QAction>
#include <QActionGroup>
#include <QAbstractButton>
#include "AppIcon.h"

#include <QApplication>
#include <QCloseEvent>
#include <QColor>
#include <QColorDialog>
#include <QComboBox>
#include <QDockWidget>
#include <QCursor>
#include <QDialogButtonBox>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDateTime>
#include <QDir>
#include <QDesktopServices>
#include <QDropEvent>
#include <QFileDialog>
#include <QFile>
#include <QFormLayout>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QProgressDialog>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScreen>
#include <QSaveFile>
#include <QSettings>
#include <QSpinBox>
#include <QPainter>
#include <QPixmap>
#include <QSplitter>
#include <QStatusBar>
#include <QStringList>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QToolBar>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <filesystem>
#include <vector>

#include "CompressDialog.h"
#include "ConvertDialog.h"
#include "BatchDialog.h"
#include "DialogCommon.h"
#include "DropListWidget.h"
#include "ExtractDialog.h"
#include "ImageToPdfDialog.h"
#include "LibreOfficeDownloader.h"
#include "EditDialogs.h"
#include "OcrDialog.h"
#include "MergeDialog.h"
#include "MetadataDialog.h"
#include "PageEditorDialog.h"
#include "PdfViewWidget.h"
#include "PrintDialog.h"
#include "RedactDialog.h"
#include "SecurityDialog.h"
#include "SignatureDialog.h"
#include "SignImageDialog.h"
#include "SplitDialog.h"
#include "WatermarkDialog.h"
#include "jianxpdf/page_selection.hpp"
#include "jianxpdf/path_util.hpp"

namespace {

QString fileExt(const QString& path) {
    const int dot = path.lastIndexOf('.');
    if (dot < 0) return QString();
    return path.mid(dot + 1).toLower();
}

// 视图状态（面板显隐、停靠侧、日志高度、窗口几何）和更新提示偏好（是否自动检查、
// 忽略过哪个版本）都存在这个 INI 里，位置 %APPDATA%\JianxPdf\JianxPdf.ini；
// 删掉这个文件就等于恢复默认（默认布局 + 启动自动检查更新）。
QSettings viewSettings() {
    return QSettings(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("JianxPdf"),
                     QStringLiteral("JianxPdf"));
}

// ---- 更新提示的持久化（和视图状态同一个 INI）----
// update/neverCheck：用户点了「永不再提示」，以后启动不再自动查更新
// update/skipped  ：用户点了「忽略此版本」，只对这一个版本生效；
//                   存的是"版本号|pre/|release"，所以预发布版被忽略后，
//                   同号的正式版发布时仍会再提示一次
// update/nextCheckAt：下一次允许自动检查的绝对时刻（毫秒时间戳），
//                   每次检查后随机推后 18–30 小时，失败则只推 1–4 小时。
//                   这样启动频率再高也不会反复打 GitHub（未登录接口限额 60 次/小时）。
const char* const kUpdateNeverCheckKey = "update/neverCheck";
const char* const kUpdateSkippedKey = "update/skipped";
const char* const kUpdateNextCheckKey = "update/nextCheckAt";

QString updateReleaseToken(const UpdateChecker::Release& release) {
    return release.version +
           (release.prerelease ? QStringLiteral("|pre") : QStringLiteral("|release"));
}

bool updateNeverCheck() {
    return viewSettings().value(QString::fromLatin1(kUpdateNeverCheckKey), false).toBool();
}

void setUpdateNeverCheck(bool never) {
    QSettings settings = viewSettings();
    settings.setValue(QString::fromLatin1(kUpdateNeverCheckKey), never);
    settings.sync();
}

QString updateSkippedToken() {
    return viewSettings().value(QString::fromLatin1(kUpdateSkippedKey)).toString();
}

void setUpdateSkippedToken(const QString& token) {
    QSettings settings = viewSettings();
    if (token.isEmpty()) {
        settings.remove(QString::fromLatin1(kUpdateSkippedKey));
    } else {
        settings.setValue(QString::fromLatin1(kUpdateSkippedKey), token);
    }
    settings.sync();
}

qint64 randomMs(qint64 minMs, qint64 maxMs) {
    if (maxMs <= minMs) return minMs;
    return QRandomGenerator::global()->bounded(minMs, maxMs + 1);
}

qint64 nextUpdateCheckAt() {
    return viewSettings().value(QString::fromLatin1(kUpdateNextCheckKey), 0).toLongLong();
}

// 把"下次可以自动检查"的时刻推到 now + [min,max] 之间（随机，避免所有人同一时间请求）
void postponeNextUpdateCheck(qint64 minMs, qint64 maxMs) {
    QSettings settings = viewSettings();
    settings.setValue(QString::fromLatin1(kUpdateNextCheckKey),
                      QDateTime::currentMSecsSinceEpoch() + randomMs(minMs, maxMs));
    settings.sync();
}

void clearNextUpdateCheck() {
    QSettings settings = viewSettings();
    settings.remove(QString::fromLatin1(kUpdateNextCheckKey));
    settings.sync();
}

// 非阻塞提示框：写书签这类主动操作要给出明确结果，但不能像模态框那样把主窗口的
// 鼠标事件拦掉（非模态窗口的教训见「框选不可用」那一版）
void showMessageBox(QWidget* parent, const QString& title, const QString& text) {
    auto* box = new QMessageBox(QMessageBox::Information, title, text, QMessageBox::Ok, parent);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setAttribute(Qt::WA_ShowWithoutActivating);
    box->setModal(false);
    box->show();
}

// 书签标题 / 页码一次改完的小窗；pageCount 决定页码上限，0 表示"没有跳转目标"
bool editOutlineItem(QWidget* parent, QString* title, int* page, int pageCount) {
    QDialog dlg(parent);
    dlg.setWindowTitle(TR("修改书签"));
    auto* layout = new QVBoxLayout(&dlg);

    auto* form = new QFormLayout();
    auto* titleEdit = new QLineEdit(*title, &dlg);
    titleEdit->setObjectName(QStringLiteral("bookmarkTitleEdit"));
    titleEdit->setMinimumWidth(260);
    auto* pageSpin = new QSpinBox(&dlg);
    pageSpin->setObjectName(QStringLiteral("bookmarkPageSpin"));
    pageSpin->setRange(0, qMax(1, pageCount));
    pageSpin->setValue(qBound(0, *page, qMax(1, pageCount)));
    // 0 号位显示成"没有跳转目标"，而不是孤零零的 0
    pageSpin->setSpecialValueText(TR("没有跳转目标"));
    form->addRow(TR("标题"), titleEdit);
    form->addRow(TR("跳到第几页"), pageSpin);
    layout->addLayout(form);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    buttons->button(QDialogButtonBox::Ok)->setText(TR("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(TR("取消"));
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

    if (dlg.exec() != QDialog::Accepted) return false;
    *title = titleEdit->text().trimmed();
    *page = pageSpin->value();
    return !title->isEmpty();
}

// 预览里"就地编辑"的动作编号：右键菜单项 -> 框选 -> 直接写文件
enum InlineAction {
    InlineNone = 0,
    InlineHighlight = 1,
    InlineUnderline = 2,
    InlineStrikeOut = 3,
    InlineSquiggly = 4,
    InlineInk = 5,
    InlineFreeText = 6,
    InlineNote = 7,
    InlineLink = 8,
    InlineReplaceText = 9,
    InlineDeleteText = 10,
    InlineReplaceImage = 11,
    InlineBookmark = 12,
    InlineAddText = 13,
    InlineCancel = -1,
};

QString inlineActionName(int action) {
    switch (action) {
        case InlineHighlight: return TR("高亮");
        case InlineUnderline: return TR("下划线");
        case InlineStrikeOut: return TR("删除线");
        case InlineSquiggly: return TR("波浪线");
        case InlineInk: return TR("手绘标记");
        case InlineFreeText: return TR("文本框");
        case InlineNote: return TR("便签");
        case InlineLink: return TR("超链接");
        case InlineReplaceText: return TR("改这里的文字");
        case InlineDeleteText: return TR("删掉这里的文字");
        case InlineReplaceImage: return TR("换这里的图片");
        case InlineAddText: return TR("在框里加文字");
        default: return TR("编辑");
    }
}

// 哪些动作是"落在文字上"的：预览里选中文字后点它们，直接用选区，不用再拖框。
// 手绘 / 便签 / 文本框 / 超链接 / 加字 / 换图片 / 书签 都是"先框一个位置"，与选区无关。
bool actionWorksOnSelection(int action) {
    switch (action) {
        case InlineHighlight:
        case InlineUnderline:
        case InlineStrikeOut:
        case InlineSquiggly:
        case InlineReplaceText:
        case InlineDeleteText:
            return true;
        default:
            return false;
    }
}

}  // namespace

MainWindow::MainWindow(std::shared_ptr<pw::Converter> converter, std::shared_ptr<pw::JobQueue> jobs,
                       QWidget* parent)
    : QMainWindow(parent), converter_(std::move(converter)), jobs_(std::move(jobs)) {
    setWindowTitle(TR("简牍Pdf — PDF/Word 转换与预览"));
    setWindowIcon(appIcon());
    // 允许把文件从资源管理器拖到窗口任意位置
    setAcceptDrops(true);
    centerOnScreen();

    createCentral();
    createFileDock();
    createBookmarkDock();

    // 版本检查器要先于菜单建好，菜单里的「检查更新…」直接用它
    updater_ = new UpdateChecker(this);
    connect(updater_, &UpdateChecker::updateAvailable, this, &MainWindow::showUpdateAvailable);
    // noUpdate 只在手动检查时发；failed / unreachable 静默检查也会发（用来记退避时间，不弹框）
    connect(updater_, &UpdateChecker::noUpdate, this, [this](const QString&) {
        QMessageBox::information(this, TR("检查更新"),
                                 TR("已经是最新版本（%1）。").arg(UpdateChecker::currentVersion()));
    });
    connect(updater_, &UpdateChecker::failed, this, [this](const QString& reason) {
        // 失败（断网 / 限流 / 404）：只退避 1–4 小时，下次还有机会重试
        postponeNextUpdateCheck(1LL * 3600 * 1000, 4LL * 3600 * 1000);
        if (!updatePromptInteractive_) return;  // 静默检查失败不打扰用户
        QMessageBox::warning(
            this, TR("检查更新"),
            TR("检查更新失败：%1；可以稍后再试，或直接访问 %2")
                .arg(reason, QStringLiteral("https://github.com/qazwsxwtc/JianxPdf/releases")));
    });

    connect(updater_, &UpdateChecker::unreachable, this, [this](const QString& reason) {
        // 连通性探了 3 次都没通：这次就不取版本，换一个随机时刻（10–60 分钟）再判断。
        // 时间点写进 INI，窗口中途关掉、下次启动还认这个点。
        const qint64 waitMs = randomMs(10LL * 60 * 1000, 60LL * 60 * 1000);
        postponeNextUpdateCheck(waitMs, waitMs);
        QTimer::singleShot(static_cast<int>(waitMs), this, [this] { checkForUpdates(false); });
        if (!updatePromptInteractive_) return;  // 静默检查不打扰
        QMessageBox::information(
            this, TR("检查更新"),
            TR("连不上 GitHub，本次先不检查更新，稍后会在随机时间自动重试（%1）。").arg(reason));
    });

    createMenus();

    connect(fileList_, &QListWidget::itemDoubleClicked, this, &MainWindow::previewSelected);

    // 预览里右键就出编辑菜单；框选完成直接落到 applyInlineEdit（只有"就地编辑"等着的框才算它的）
    connect(viewer_, &PdfViewWidget::contextMenuRequested, this, &MainWindow::showPreviewMenu);
    connect(viewer_, &PdfViewWidget::rectSelected, this, &MainWindow::applyInlineEdit);
    // 预览里选字复制成功后写一行日志：用户能确认"确实复制到了"，不用去黏贴一下才知道
    connect(viewer_, &PdfViewWidget::selectionCopied, this, [this](const QString& text) {
        appendLog(TR("已复制预览里选中的 %1 个字符").arg(text.size()));
    });
    // 重新按下开始选新的一段：之前那次"改字体"的上下文作废（下次点字体菜单以新文件为准）
    connect(viewer_, &PdfViewWidget::selectionStarted, this, [this] {
        selFontActive_ = false;
        selFontBlocks_.clear();
        selFontBase_.clear();
        // 新选区从头开始：上一段调的粗/斜/颜色/字号不该跟过来
        // （Word 里换一段字，字体取的是那段文字自己的样子）
        selFont_ = SelectionFont{};
    });

    // core 的 JobQueue 在 worker 线程回调，这里用 QueuedConnection 切回 UI 线程
    jobs_->setListener([this](const pw::JobInfo& info) {
        QMetaObject::invokeMethod(
            this, [this, info] { applyJob(info); }, Qt::QueuedConnection);
    });

    // 状态栏不再常驻"PDF 后端 / LibreOffice"这类提示；能力详情看日志首屏或菜单里
    // 的"能力报告"。日志只写一次报告，方便排错但不在界面上常驻显示。
    const std::string report = converter_->capabilityReport();
    appendLog(QString::fromStdString(report));

    // 上一次退出时的视图状态（面板显隐/停靠侧/日志高度/窗口几何）优先于默认值
    restoreViewState();

    // 启动时的不定时版本检查：这次启动是否"轮到"，上次检查后随机等 18–30 小时才再查；
    // 轮到的话也不在启动那一刻发请求，而是启动后 10 秒–3 分钟之间随机挑个时刻，
    // 免得一批客户端同时打 GitHub（未登录接口限额只有 60 次/小时）。
    if (!updateNeverCheck() && nextUpdateCheckAt() <= QDateTime::currentMSecsSinceEpoch()) {
        const int delaySec = static_cast<int>(randomMs(10000, 180000) / 1000);
        QTimer::singleShot(delaySec * 1000, this, [this] { checkForUpdates(false); });
    }
}

MainWindow::~MainWindow() {
    jobs_->setListener(nullptr);
}

void MainWindow::createCentral() {
    // ---- 预览 + 日志（导航按钮放工具栏）----
    // 用竖直 QSplitter：日志窗口可以由用户自己拖高度，也可以在「视图 → 日志窗口」里隐藏，
    // 隐藏后预览区自动铺满整个中央区域；显示时回到上次拖出来的高度。
    auto* central = new QWidget(this);
    auto* layout = new QVBoxLayout(central);
    layout->setContentsMargins(0, 0, 0, 0);

    splitter_ = new QSplitter(Qt::Vertical, central);
    splitter_->setObjectName(QStringLiteral("centralSplitter"));
    splitter_->setChildrenCollapsible(false);

    viewer_ = new PdfViewWidget(converter_->pdfBackend(), splitter_);
    splitter_->addWidget(viewer_);

    logView_ = new QPlainTextEdit(splitter_);
    logView_->setObjectName(QStringLiteral("logView"));
    logView_->setReadOnly(true);
    logView_->setMaximumBlockCount(2000);
    logView_->setMinimumHeight(60);
    splitter_->addWidget(logView_);

    splitter_->setStretchFactor(0, 1);
    splitter_->setStretchFactor(1, 0);
    splitter_->setSizes({640, 140});
    layout->addWidget(splitter_);

    setCentralWidget(central);

    // 底部最下面这一行统一定居：导航按钮和任务进度都靠右，左边留空。
    // 这样"上一页/下一页/放大/缩小/页码/百分比"和进度条同排，预览区不再被单独占一行。
    statusBar()->setMinimumHeight(30);
    if (QWidget* nav = viewer_->navBar()) {
        // 不给 stretch：只按自身宽度排在进度条左边，左边剩下的是状态文字
        statusBar()->addPermanentWidget(nav);
    }

    // 任务进度：一条 6px 的圆角细条 + 一句文字（"转换中 40%"）。
    // 关键点是**空闲就整条隐藏**——以前是一个常驻的空槽 + "0%"，占了位置又没信息，
    // 看着还像界面底部裂了一条缝。进度由 applyJob 汇总整个 JobQueue 得到，见 refreshJobProgress。
    progressHost_ = new QWidget(this);
    progressHost_->setObjectName(QStringLiteral("jobProgress"));
    auto* progressLayout = new QHBoxLayout(progressHost_);
    progressLayout->setContentsMargins(0, 0, 2, 0);
    progressLayout->setSpacing(8);

    progress_ = new QProgressBar(progressHost_);
    progress_->setObjectName(QStringLiteral("progressBar"));
    progress_->setRange(0, 100);
    progress_->setValue(0);
    progress_->setTextVisible(false);   // 数字交给右边的标签，条里不挤字
    progress_->setFixedSize(110, 6);
    progress_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    progressLayout->addWidget(progress_, 0, Qt::AlignVCenter);

    progressText_ = new QLabel(progressHost_);
    progressText_->setObjectName(QStringLiteral("progressText"));
    progressText_->setStyleSheet(QStringLiteral("color:#444; font-size:11px;"));
    progressLayout->addWidget(progressText_, 0, Qt::AlignVCenter);

    progressHost_->setStyleSheet(QStringLiteral(
        "#progressBar { background:#dadada; border:none; border-radius:3px; }"
        "#progressBar::chunk { background:#2f6fde; border-radius:3px; }"));
    progressHost_->hide();
    statusBar()->addPermanentWidget(progressHost_);
}

void MainWindow::createFileDock() {
    // 待处理文件放独立面板：可停靠左/右、可拖出来当浮动窗口
    fileDock_ = new QDockWidget(TR("待处理文件"), this);
    fileDock_->setObjectName(QStringLiteral("fileDock"));
    fileDock_->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);
    fileDock_->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);

    auto* panel = new QWidget(fileDock_);
    panel->setMinimumWidth(250);
    auto* layout = new QVBoxLayout(panel);
    layout->setContentsMargins(6, 6, 6, 6);

    auto* hint = new QLabel(TR("双击 PDF 可预览；可直接把文件拖到这里"), panel);
    hint->setStyleSheet(QStringLiteral("color:#666;"));
    layout->addWidget(hint);

    // 列表自己也收拖放：用户把文件拖到面板上时就加进列表
    auto* dropList = new DropListWidget(panel);
    dropList->setExtensions(supportedExtensions());
    fileList_ = dropList;
    fileList_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    // 右键菜单：删除 / 清空 / 重命名（重命名改的是磁盘上的真实文件名）
    fileList_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(fileList_, &QWidget::customContextMenuRequested, this, &MainWindow::showFileListMenu);
    layout->addWidget(fileList_, 1);
    connect(dropList, &DropListWidget::filesDropped, this, [this](const QStringList& paths) {
        if (addPathsToFileList(paths) > 0 && paths.size() == 1) previewPath(paths.first());
    });

    auto* row = new QHBoxLayout();
    auto* addBtn = new QPushButton(TR("添加文件"), panel);
    auto* removeBtn = new QPushButton(TR("移除选中"), panel);
    row->addWidget(addBtn);
    row->addWidget(removeBtn);
    layout->addLayout(row);

    fileDock_->setWidget(panel);
    addDockWidget(Qt::LeftDockWidgetArea, fileDock_);

    connect(addBtn, &QPushButton::clicked, this, &MainWindow::addFiles);
    connect(removeBtn, &QPushButton::clicked, this, &MainWindow::removeSelected);
}

void MainWindow::createBookmarkDock() {
    // 书签和"目录"在 PDF 里是同一棵 /Outlines 树，所以只做一个面板
    bookmarkDock_ = new QDockWidget(TR("书签 / 目录"), this);
    bookmarkDock_->setObjectName(QStringLiteral("bookmarkDock"));
    bookmarkDock_->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);
    bookmarkDock_->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);

    auto* panel = new QWidget(bookmarkDock_);
    panel->setMinimumWidth(250);
    auto* layout = new QVBoxLayout(panel);
    layout->setContentsMargins(6, 6, 6, 6);

    auto* hint = new QLabel(TR("双击条目跳到对应页；改完点「应用」另存为 _书签.pdf"), panel);
    hint->setObjectName(QStringLiteral("bookmarkHint"));
    hint->setStyleSheet(QStringLiteral("color:#666;"));
    hint->setWordWrap(true);
    layout->addWidget(hint);

    bookmarkTree_ = new QTreeWidget(panel);
    bookmarkTree_->setObjectName(QStringLiteral("bookmarkTree"));
    bookmarkTree_->setColumnCount(2);
    bookmarkTree_->setHeaderLabels({TR("标题"), TR("页")});
    // 标题列吃掉剩余宽度、页码列按内容收窄：长标题不会被截断，页码列也不占地方。
    // 必须先关掉 header 的 stretchLastSection，否则最后一列会把剩余宽度全吃掉。
    bookmarkTree_->header()->setStretchLastSection(false);
    bookmarkTree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    bookmarkTree_->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    bookmarkTree_->setAlternatingRowColors(true);
    bookmarkTree_->setSelectionMode(QAbstractItemView::SingleSelection);
    bookmarkTree_->setUniformRowHeights(true);
    layout->addWidget(bookmarkTree_, 1);

    // 两行按钮：先增删改，再排序 / 落盘
    auto* row1 = new QHBoxLayout();
    auto* addSiblingBtn = new QPushButton(TR("新增同级"), panel);
    addSiblingBtn->setObjectName(QStringLiteral("bookmarkAddSibling"));
    addSiblingBtn->setToolTip(TR("在当前书签的同一层插入一条新书签"));
    auto* addChildBtn = new QPushButton(TR("新增子级"), panel);
    addChildBtn->setObjectName(QStringLiteral("bookmarkAddChild"));
    addChildBtn->setToolTip(TR("在当前书签下面插入一条下一层书签"));
    auto* editBtn = new QPushButton(TR("修改"), panel);
    editBtn->setObjectName(QStringLiteral("bookmarkEdit"));
    editBtn->setToolTip(TR("改标题和跳转页码"));
    row1->addWidget(addSiblingBtn);
    row1->addWidget(addChildBtn);
    row1->addWidget(editBtn);
    layout->addLayout(row1);

    auto* row2 = new QHBoxLayout();
    auto* removeBtn = new QPushButton(TR("删除"), panel);
    removeBtn->setObjectName(QStringLiteral("bookmarkRemove"));
    auto* upBtn = new QPushButton(TR("上移"), panel);
    upBtn->setObjectName(QStringLiteral("bookmarkUp"));
    auto* downBtn = new QPushButton(TR("下移"), panel);
    downBtn->setObjectName(QStringLiteral("bookmarkDown"));
    row2->addWidget(removeBtn);
    row2->addWidget(upBtn);
    row2->addWidget(downBtn);
    layout->addLayout(row2);

    auto* row3 = new QHBoxLayout();
    auto* applyBtn = new QPushButton(TR("应用"), panel);
    applyBtn->setObjectName(QStringLiteral("bookmarkApply"));
    applyBtn->setToolTip(TR("把当前这棵树写进文档，另存为 <原名>_书签.pdf"));
    auto* exportBtn = new QPushButton(TR("导出…"), panel);
    exportBtn->setObjectName(QStringLiteral("bookmarkExport"));
    exportBtn->setToolTip(TR("把书签导出成文本或 JSON"));
    row3->addWidget(applyBtn);
    row3->addWidget(exportBtn);
    layout->addLayout(row3);

    bookmarkDock_->setWidget(panel);
    // 默认靠右：左侧留给"待处理文件"，同侧时两者会各占一条，不会互相挡
    addDockWidget(Qt::RightDockWidgetArea, bookmarkDock_);

    connect(addSiblingBtn, &QPushButton::clicked, this, [this] { bookmarkAdd(false); });
    connect(addChildBtn, &QPushButton::clicked, this, [this] { bookmarkAdd(true); });
    connect(editBtn, &QPushButton::clicked, this, &MainWindow::bookmarkEdit);
    connect(removeBtn, &QPushButton::clicked, this, &MainWindow::bookmarkRemove);
    connect(upBtn, &QPushButton::clicked, this, [this] { bookmarkMove(-1); });
    connect(downBtn, &QPushButton::clicked, this, [this] { bookmarkMove(1); });
    connect(applyBtn, &QPushButton::clicked, this, &MainWindow::bookmarkApply);
    connect(exportBtn, &QPushButton::clicked, this, &MainWindow::bookmarkExport);
    connect(bookmarkTree_, &QTreeWidget::itemDoubleClicked, this, &MainWindow::bookmarkActivated);
    // 面板被拖走、拖成浮动、点标题栏关掉：菜单勾选跟着真实状态走
    connect(bookmarkDock_, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        if (bookmarkShowAct_ != nullptr) bookmarkShowAct_->setChecked(visible);
        if (bookmarkHideAct_ != nullptr) bookmarkHideAct_->setChecked(!visible);
    });
}

void MainWindow::setBookmarksVisible(bool visible) {
    if (bookmarkDock_ == nullptr) return;
    bookmarkDock_->setVisible(visible);
    if (visible) bookmarkDock_->raise();
    if (bookmarkShowAct_ != nullptr) bookmarkShowAct_->setChecked(visible);
    if (bookmarkHideAct_ != nullptr) bookmarkHideAct_->setChecked(!visible);
}

void MainWindow::rebuildBookmarkTree(const std::vector<pw::OutlineItem>& items) {
    if (bookmarkTree_ == nullptr) return;
    bookmarkTree_->clear();

    // chain[k] = 当前第 k 层的"最近一次出现的节点"，新项按 level 挂到 chain[level-1] 下面
    std::vector<QTreeWidgetItem*> chain;
    for (const pw::OutlineItem& src : items) {
        auto* item = new QTreeWidgetItem();
        const QString title = QString::fromStdString(src.title);
        item->setText(0, title);
        item->setText(1, src.page > 0 ? QString::number(src.page) : QString());
        // 面板窄的时候标题会被省略号截掉，悬停能看到全文
        item->setToolTip(0, title);
        item->setToolTip(1, src.page > 0 ? TR("跳到第 %1 页").arg(src.page)
                                         : TR("没有跳转目标"));
        item->setData(0, Qt::UserRole, src.page);

        int level = src.level < 0 ? 0 : src.level;
        // 最多只往下走一层：数据里跳级（比如 0 → 2）就夹到当前层数
        if (level > static_cast<int>(chain.size())) level = static_cast<int>(chain.size());
        if (level == 0 || chain.empty()) {
            bookmarkTree_->addTopLevelItem(item);
            chain.assign(1, item);
        } else {
            QTreeWidgetItem* parent = chain[static_cast<std::size_t>(level - 1)];
            parent->addChild(item);
            chain.resize(static_cast<std::size_t>(level));
            chain.push_back(item);
        }
    }
    bookmarkTree_->expandAll();
}

void MainWindow::collectBookmarks(QTreeWidgetItem* node, int level,
                                  std::vector<pw::OutlineItem>& out) const {
    for (int i = 0; i < node->childCount(); ++i) {
        QTreeWidgetItem* child = node->child(i);
        pw::OutlineItem item;
        item.title = child->text(0).toStdString();
        item.page = child->data(0, Qt::UserRole).toInt();
        item.level = level;
        out.push_back(item);
        collectBookmarks(child, level + 1, out);
    }
}

void MainWindow::refreshBookmarkTree(const QString& path) {
    if (bookmarkTree_ == nullptr) return;
    bookmarkTree_->clear();
    bookmarkPath_ = path;
    if (path.isEmpty() || fileExt(path) != QStringLiteral("pdf")) return;

    auto backend = converter_ != nullptr ? converter_->pdfBackend() : nullptr;
    if (backend == nullptr) return;
    const pw::Result<std::vector<pw::OutlineItem>> res =
        backend->outline(pw::fsPath(path.toUtf8().toStdString()), std::string());
    if (!res.ok()) {
        appendLog(TR("读取书签失败: ") + QString::fromStdString(res.status().message()));
        return;
    }
    rebuildBookmarkTree(res.value());
    appendLog(TR("已读取书签: ") + QString::number(res.value().size()) + TR(" 条"));
}

void MainWindow::bookmarkAdd(bool asChild) {
    if (bookmarkTree_ == nullptr) return;
    if (bookmarkPath_.isEmpty()) {
        appendLog(TR("先在左边预览一个 PDF，再来编辑它的书签"));
        return;
    }

    const int pageCount = viewer_ != nullptr ? viewer_->pageCount() : 0;
    QTreeWidgetItem* current = bookmarkTree_->currentItem();
    int page = current != nullptr ? current->data(0, Qt::UserRole).toInt() : 0;
    if (page <= 0 && viewer_ != nullptr) page = viewer_->currentPage();

    QString title = asChild ? TR("新的子书签") : TR("新的书签");
    if (!editOutlineItem(this, &title, &page, pageCount)) return;

    auto* item = new QTreeWidgetItem();
    item->setText(0, title);
    item->setText(1, page > 0 ? QString::number(page) : QString());
    item->setData(0, Qt::UserRole, page);

    if (asChild) {
        // 选中的项就是父项；没选中就退化成顶级
        if (current != nullptr) {
            current->addChild(item);
            current->setExpanded(true);
        } else {
            bookmarkTree_->addTopLevelItem(item);
        }
    } else if (current != nullptr && current->parent() != nullptr) {
        QTreeWidgetItem* parent = current->parent();
        parent->insertChild(parent->indexOfChild(current) + 1, item);
        parent->setExpanded(true);
    } else if (current != nullptr) {
        bookmarkTree_->insertTopLevelItem(bookmarkTree_->indexOfTopLevelItem(current) + 1, item);
    } else {
        bookmarkTree_->addTopLevelItem(item);
    }
    bookmarkTree_->setCurrentItem(item);
    appendLog(TR("已新增书签: ") + title);
}

void MainWindow::bookmarkEdit() {
    if (bookmarkTree_ == nullptr) return;
    QTreeWidgetItem* item = bookmarkTree_->currentItem();
    if (item == nullptr) {
        appendLog(TR("先选中一条书签再改"));
        return;
    }
    const int pageCount = viewer_ != nullptr ? viewer_->pageCount() : 0;
    QString title = item->text(0);
    int page = item->data(0, Qt::UserRole).toInt();
    if (!editOutlineItem(this, &title, &page, pageCount)) return;
    item->setText(0, title);
    item->setText(1, page > 0 ? QString::number(page) : QString());
    item->setData(0, Qt::UserRole, page);
    appendLog(TR("已修改书签: ") + title + TR(" → 第 ") + QString::number(page) +
              TR(" 页"));
}

void MainWindow::bookmarkRemove() {
    if (bookmarkTree_ == nullptr) return;
    QTreeWidgetItem* item = bookmarkTree_->currentItem();
    if (item == nullptr) {
        appendLog(TR("先选中一条书签再删"));
        return;
    }
    const QString title = item->text(0);
    QTreeWidgetItem* parent = item->parent();
    if (parent != nullptr) {
        delete parent->takeChild(parent->indexOfChild(item));
    } else {
        delete bookmarkTree_->takeTopLevelItem(bookmarkTree_->indexOfTopLevelItem(item));
    }
    appendLog(TR("已删除书签: ") + title);
}

void MainWindow::bookmarkMove(int delta) {
    if (bookmarkTree_ == nullptr || delta == 0) return;
    QTreeWidgetItem* item = bookmarkTree_->currentItem();
    if (item == nullptr) return;
    QTreeWidgetItem* parent = item->parent();
    const int index = parent != nullptr ? parent->indexOfChild(item)
                                        : bookmarkTree_->indexOfTopLevelItem(item);
    const int target = index + (delta > 0 ? 1 : -1);
    const int count = parent != nullptr ? parent->childCount() : bookmarkTree_->topLevelItemCount();
    if (index < 0 || target < 0 || target >= count) return; // 已经在头/尾

    if (parent != nullptr) {
        QTreeWidgetItem* moved = parent->takeChild(index);
        parent->insertChild(target, moved);
    } else {
        QTreeWidgetItem* moved = bookmarkTree_->takeTopLevelItem(index);
        bookmarkTree_->insertTopLevelItem(target, moved);
    }
    bookmarkTree_->setCurrentItem(item);
}

void MainWindow::bookmarkApply() {
    if (bookmarkTree_ == nullptr || bookmarkPath_.isEmpty()) {
        appendLog(TR("先预览一个 PDF，再来写书签"));
        return;
    }

    std::vector<pw::OutlineItem> items;
    collectBookmarks(bookmarkTree_->invisibleRootItem(), 0, items);

    auto backend = converter_ != nullptr ? converter_->pdfBackend() : nullptr;
    if (backend == nullptr) return;

    const std::filesystem::path input(bookmarkPath_.toStdString());
    const std::filesystem::path output =
        input.parent_path() / (input.stem().string() + pw::i18n::t("_书签.pdf"));
    const pw::Status st = backend->setOutline(input, output, items, std::string());
    if (!st.ok()) {
        appendLog(TR("写入书签失败: ") + QString::fromStdString(st.message()));
        showMessageBox(this, TR("写入书签失败"), QString::fromStdString(st.message()));
        return;
    }
    const QString outPath = QString::fromStdString(output.string());
    appendLog(TR("已写入 ") + QString::number(items.size()) + TR(" 条书签 -> ") +
              outPath);
    showMessageBox(this, TR("书签已写入"),
                   TR("已写入 %1 条书签：\n%2").arg(items.size()).arg(outPath));
}

void MainWindow::bookmarkExport() {
    if (bookmarkTree_ == nullptr) return;
    if (bookmarkTree_->topLevelItemCount() == 0) {
        appendLog(TR("当前文档没有书签可导出"));
        return;
    }

    std::vector<pw::OutlineItem> items;
    collectBookmarks(bookmarkTree_->invisibleRootItem(), 0, items);

    QString suggested;
    if (!bookmarkPath_.isEmpty()) {
        const std::filesystem::path input(bookmarkPath_.toStdString());
        suggested = QString::fromStdString((input.parent_path() / (input.stem().string() + pw::i18n::t("_书签.txt"))).string());
    }
    const QString path = QFileDialog::getSaveFileName(
        this, TR("导出书签"), suggested,
        TR("文本 (*.txt);;JSON (*.json)"));
    if (path.isEmpty()) return;

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        appendLog(TR("写不了: ") + path);
        return;
    }
    QTextStream out(&file);
    out.setEncoding(QStringConverter::Utf8);

    if (fileExt(path) == QStringLiteral("json")) {
        // 与 C ABI 的 pw_pdf_outline 同一套字段，web 壳可以直接吃
        out << "[\n";
        for (std::size_t i = 0; i < items.size(); ++i) {
            out << "  {\"title\": \"" << QString::fromStdString(items[i].title).replace('"', "\\\"")
                << "\", \"page\": " << items[i].page << ", \"level\": " << items[i].level << "}";
            if (i + 1 < items.size()) out << ",";
            out << "\n";
        }
        out << "]\n";
    } else {
        // 与 CLI 的 outline --txt 一致：层级 <TAB> 页码 <TAB> 标题
        for (const pw::OutlineItem& item : items) {
            out << item.level << "\t" << item.page << "\t" << QString::fromStdString(item.title) << "\n";
        }
    }
    file.close();
    appendLog(TR("已导出书签 -> ") + path);
}

void MainWindow::bookmarkActivated(QTreeWidgetItem* item, int column) {
    Q_UNUSED(column);
    if (item == nullptr || viewer_ == nullptr) return;
    const int page = item->data(0, Qt::UserRole).toInt();
    if (page <= 0) return; // 没有跳转目标的条目
    viewer_->showPage(page);
}

// ---- 预览里的直接编辑 -------------------------------------------------------
//
// 之前每个编辑功能都是"开窗口 → 填页码和四个坐标 → 保存"，用户反馈"只能预览、改不了"。
// 这里补一条就地路径：在页面上右键选动作，然后在页面上拖一个框，松手就写文件，
// 写完把预览切到结果文件并留在同一页——改完立刻看得见，不用来回填坐标。

void MainWindow::showPreviewMenu(int page, const QPoint& globalPos) {
    if (viewer_ == nullptr || viewer_->currentPath().isEmpty()) {
        appendLog(TR("预览里还没有打开的 PDF，先双击一个 PDF 再改"));
        return;
    }

    QMenu menu(this);
    menu.setObjectName(QStringLiteral("previewMenu"));
    // 预览里已经选中了文字：最上面先给「复制所选文字」（Ctrl+C 是同一个动作）
    QAction* copySelAct = menu.addAction(TR("复制所选文字（Ctrl+C）"));
    copySelAct->setEnabled(viewer_->hasSelection());
    if (!copySelAct->isEnabled()) copySelAct->setToolTip(TR("先在页面上按住左键拖动选中一段文字"));
    menu.addSeparator();
    // 有选中时，下面这几个"落在文字上"的动作直接吃选区（不再拖框）；没选中才是拖框。
    // 手绘 / 便签 / 文本框 / 超链接 / 加字 / 换图 这些本来就是"框出一个位置"，与选区无关，保持原样。
    const bool hasSel = viewer_->hasSelection();
    auto add = [this, &menu](const QString& text, int action) {
        QAction* act = menu.addAction(text);
        act->setData(action);
        return act;
    };
    add(hasSel ? TR("高亮所选文字") : TR("高亮（拖框）"), InlineHighlight);
    add(hasSel ? TR("下划线所选文字") : TR("下划线（拖框）"), InlineUnderline);
    add(hasSel ? TR("删除线所选文字") : TR("删除线（拖框）"), InlineStrikeOut);
    add(hasSel ? TR("波浪线所选文字") : TR("波浪线（拖框）"), InlineSquiggly);
    add(TR("手绘标记（拖框）"), InlineInk);
    menu.addSeparator();
    add(TR("文本框注释…（拖框后写字）"), InlineFreeText);
    add(TR("便签…（拖框后写字）"), InlineNote);
    add(TR("超链接…（拖框后填网址）"), InlineLink);
    menu.addSeparator();
    add(hasSel ? TR("改这里的文字…（用选中范围）") : TR("改这里的文字…（拖框自动带出原文）"),
        InlineReplaceText);
    add(hasSel ? TR("删掉这里的文字（用选中范围）") : TR("删掉这里的文字（拖框）"), InlineDeleteText);
    add(TR("在这里加文字…（拖框后打字）"), InlineAddText);
    add(TR("换这里的图片…（拖框后选图）"), InlineReplaceImage);
    menu.addSeparator();

    // ---- 字体：选着字的时候才给，展开就是加粗 / 斜体 / 字体颜色 / 字体大小 ----
    // 每一项的 data 是 "font:xxx" 字符串，和下面 InlineAction 的整数 data 区分开
    QMenu* fontMenu = menu.addMenu(TR("字体"));
    fontMenu->setEnabled(hasSel);
    if (!hasSel) fontMenu->setToolTip(TR("先在页面上按住左键拖动选中一段文字"));
    QAction* boldAct = fontMenu->addAction(TR("加粗"));
    boldAct->setCheckable(true);
    boldAct->setChecked(hasSel && selFont_.bold);
    boldAct->setData(QStringLiteral("font:bold"));
    QAction* italicAct = fontMenu->addAction(TR("斜体"));
    italicAct->setCheckable(true);
    italicAct->setChecked(hasSel && selFont_.italic);
    italicAct->setData(QStringLiteral("font:italic"));
    QMenu* colorMenu = fontMenu->addMenu(TR("字体颜色"));
    {
        // 常用色板：第一个是 Word 里的「自动」（就是黑），其余是几个一眼能认出来的颜色。
        // 小色块用 QPixmap 现画，不额外带图标资源
        struct Swatch {
            const char* hex;
            const char* zh;
        };
        static const Swatch kSwatches[] = {
            {"", "自动（黑）"}, {"#000000", "黑"},   {"#595959", "深灰"}, {"#A6A6A6", "灰"},
            {"#C00000", "红"},  {"#ED7D31", "橙"},  {"#FFC000", "黄"},   {"#00B050", "绿"},
            {"#00B0F0", "青"},  {"#0070C0", "蓝"},  {"#7030A0", "紫"},   {"#FFFFFF", "白"},
        };
        for (const Swatch& s : kSwatches) {
            const QColor color(s.hex[0] == '\0' ? "#000000" : s.hex);
            QPixmap chip(14, 14);
            chip.fill(color);
            QPainter pen(&chip);
            pen.setPen(QColor(0, 0, 0, 90));
            pen.drawRect(0, 0, chip.width() - 1, chip.height() - 1);
            pen.end();
            QAction* act = colorMenu->addAction(QIcon(chip), TR(s.zh));
            act->setData(QStringLiteral("font:color:%1").arg(QString::fromLatin1(s.hex)));
        }
        colorMenu->addSeparator();
        QAction* more = colorMenu->addAction(TR("更多颜色…"));
        more->setData(QStringLiteral("font:color:custom"));
    }
    QMenu* sizeMenu = fontMenu->addMenu(TR("字体大小"));
    {
        // Word 的字号表（磅值和「初号…八号」的对应关系与 Word 一致）
        struct WordSize {
            const char* zh;
            const char* pt;
        };
        static const WordSize kSizes[] = {
            {"初号", "42"},  {"小初", "36"},  {"一号", "26"},  {"小一", "24"},  {"二号", "22"},
            {"小二", "18"},  {"三号", "16"},  {"小三", "15"},  {"四号", "14"},  {"小四", "12"},
            {"五号", "10.5"}, {"小五", "9"},  {"六号", "7.5"}, {"小六", "6.5"}, {"七号", "5.5"},
            {"八号", "5"},
        };
        for (const WordSize& s : kSizes) {
            const QString pt = QString::fromLatin1(s.pt);
            // 中文界面显示「五号（10.5）」，英文界面没有对应的字号名，只显示磅值
            const QString label = pw::i18n::effective() == pw::i18n::Lang::En
                                      ? TR("%1 磅").arg(pt)
                                      : QStringLiteral("%1（%2）").arg(TR(s.zh), pt);
            QAction* act = sizeMenu->addAction(label);
            act->setData(QStringLiteral("font:size:%1").arg(pt));
            if (hasSel && qAbs(selFont_.sizePt - pt.toDouble()) < 0.01) {
                act->setCheckable(true);
                act->setChecked(true);
            }
        }
        sizeMenu->addSeparator();
        QAction* custom = sizeMenu->addAction(TR("其它字号…"));
        custom->setData(QStringLiteral("font:size:custom"));
    }
    menu.addSeparator();
    add(TR("在第 %1 页加书签").arg(page), InlineBookmark);
    add(TR("取消框选"), InlineCancel);
    menu.addSeparator();
    // 打印不是"框选动作"，单独一个 action，不参与下面的 InlineAction 分支
    auto* printPageAct = menu.addAction(TR("打印这一页…"));
    printPageAct->setToolTip(TR("打开打印窗口，页码预填为当前这一页"));

    QAction* chosen = menu.exec(globalPos);
    if (chosen == nullptr) return;
    if (chosen == copySelAct) {
        viewer_->copySelection();  // 复制本身由 selectionCopied 那条链写日志
        return;
    }
    if (chosen == printPageAct) {
        openPrintDialog(page);
        return;
    }
    // 「字体」子菜单里的项用字符串 data（font:…），和下面 InlineAction 的整数 data 分开走
    if (chosen->data().typeId() == QMetaType::QString) {
        setSelectionFontFromMenu(chosen);
        return;
    }
    const int action = chosen->data().toInt();
    if (action == InlineNone) return;
    if (action == InlineCancel) {
        inlineAction_ = 0;
        viewer_->setSelectMode(false);
        appendLog(TR("已取消框选"));
        return;
    }
    if (action == InlineBookmark) {
        addBookmarkHere(page);
        return;
    }
    startInlineEdit(action);
}

void MainWindow::startInlineEdit(int action) {
    if (viewer_ == nullptr) return;
    // 已经选中了文字、而这个动作又是"落在文字上"的：直接用选区做，不必再拖一次框
    // （拖框那套仍然留着——没选中时点这些菜单项就是原来的行为）
    if (viewer_->hasSelection() && actionWorksOnSelection(action)) {
        applyInlineEditSelection(action);
        return;
    }
    inlineAction_ = action;
    viewer_->setSelectMode(true);
    appendLog(TR("「%1」：在第 %2 页（或其它页）上拖一个框，松手即写入；右键可取消")
                  .arg(inlineActionName(action))
                  .arg(viewer_->currentPage()));
}

void MainWindow::applyInlineEditSelection(int action) {
    if (viewer_ == nullptr) return;
    const QVector<PdfViewWidget::SelectionBlock> blocks = viewer_->selectionBlocks();
    if (blocks.isEmpty()) return;

    const QString picked = viewer_->selectedText();
    if (action == InlineReplaceText || action == InlineDeleteText) {
        // 改字 / 删字都是"一块"：和拖一个大框等价，取第一页那几行的外接矩形
        QRectF box;
        for (const PdfViewWidget::SelectionBlock& b : blocks) {
            if (b.page != blocks.first().page) continue;
            box = box.isNull() ? b.rect : box.united(b.rect);
        }
        if (blocks.last().page != blocks.first().page) {
            appendLog(TR("跨页选中：改字 / 删字只处理第 %1 页").arg(blocks.first().page));
        }
        inlineAction_ = action;
        applyInlineEdits({{blocks.first().page, box}}, picked);
        return;
    }

    // 高亮 / 下划线 / 删除线 / 波浪线：每一行一块，多行就是多条批注，按原来的页面顺序落
    QVector<QPair<int, QRectF>> areas;
    for (const PdfViewWidget::SelectionBlock& b : blocks) areas.append(qMakePair(b.page, b.rect));
    inlineAction_ = action;
    applyInlineEdits(areas, picked);
}

void MainWindow::applyInlineEdit(int page, const QRectF& rect) {
    applyInlineEdits({{page, rect}}, QString());
}

void MainWindow::setSelectionFontFromMenu(QAction* chosen) {
    if (chosen == nullptr || viewer_ == nullptr || !viewer_->hasSelection()) return;
    const QStringList parts = chosen->data().toString().split(QLatin1Char(':'));
    if (parts.size() < 2) return;
    const QString what = parts.at(1);
    const QString spec = parts.mid(2).join(QLatin1Char(':'));
    if (what == QLatin1String("bold")) {
        selFont_.bold = !selFont_.bold;
    } else if (what == QLatin1String("italic")) {
        selFont_.italic = !selFont_.italic;
    } else if (what == QLatin1String("color")) {
        if (spec == QLatin1String("custom")) {
            const QColor start(selFont_.colorHex.isEmpty() ? QStringLiteral("#000000")
                                                           : selFont_.colorHex);
            // 这里不能用 QColorDialog::getColor()：Windows 上它默认开的是系统原生取色器，
            // 而我们是"右键菜单刚关掉"就直接弹它，主窗口还没重新拿到激活状态，原生对话框
            // 会被立刻取消 —— 用户看到的是"挑完颜色点确定没反应"（返回的 QColor 是无效的）。
            // 用 Qt 自己的取色面板（DontUseNativeDialog）就不受窗口激活状态影响，
            // 也不受系统主题/DPI 影响，行为在哪台机器上都一样。
            QColorDialog dlg(start, this);
            dlg.setOption(QColorDialog::DontUseNativeDialog, true);
            dlg.setWindowTitle(TR("选字体颜色"));
            if (dlg.exec() != QDialog::Accepted) return;  // 取消：什么都不改
            const QColor picked = dlg.currentColor();
            if (!picked.isValid()) return;
            selFont_.colorHex = picked.name();
        } else {
            selFont_.colorHex = spec;  // 空串 = 自动（黑）
        }
    } else if (what == QLatin1String("size")) {
        if (spec == QLatin1String("custom")) {
            bool ok = false;
            const double value = QInputDialog::getDouble(
                this, TR("字体大小"), TR("磅值（5–200，和 Word 一样 1 磅 = 1/72 英寸）："),
                selFont_.sizePt > 0.0 ? selFont_.sizePt : 12.0, 5.0, 200.0, 1, &ok);
            if (!ok) return;
            selFont_.sizePt = value;
        } else {
            selFont_.sizePt = spec.toDouble();
        }
    } else {
        return;
    }
    applySelectionFont();
}

// 把选中文字按 selFont_ 重新排一遍：逐行"白底盖原文 + 写新字"。
// 每次都从 selFontBase_（这段文字还没被改过的那份文件）出发，所以连着调加粗→斜体→颜色
// 不会在已经写过的字上再盖一遍（那样复制出来就是双份文字）。
void MainWindow::applySelectionFont() {
    if (viewer_ == nullptr) return;
    auto backend = converter_ ? converter_->pdfBackend() : nullptr;
    if (backend == nullptr) return;
    if (!selFontActive_) {
        const QString path = viewer_->currentPath();
        const QVector<PdfViewWidget::SelectionBlock> blocks = viewer_->selectionBlocks();
        if (path.isEmpty() || blocks.isEmpty()) {
            appendLog(TR("选区没了，重新拖选一段文字再改字体"));
            return;
        }
        selFontBase_ = path;
        selFontBlocks_.clear();
        for (const PdfViewWidget::SelectionBlock& b : blocks) {
            selFontBlocks_.append(SelectionRun{b.page, b.rect, b.text, b.size});
        }
        selFontPage_ = blocks.first().page;
        selFontActive_ = true;
    }
    if (selFontBlocks_.isEmpty()) return;
    if (viewer_->currentPath() != selFontBase_ &&
        viewer_->currentPath() != inlineOutputPath(selFontBase_)) {
        // 预览已经换到别的文件上（用户打开了新文件）：这段文字的对不上，重来一次
        selFontActive_ = false;
        applySelectionFont();
        return;
    }

    const QString output = inlineOutputPath(selFontBase_);
    const QFileInfo outInfo(output);
    const bool inPlace =
        QFileInfo(output).absoluteFilePath() == QFileInfo(selFontBase_).absoluteFilePath();
    QString target = output;
    if (inPlace) {
        target = QDir(outInfo.absolutePath())
                     .filePath(outInfo.completeBaseName() +
                               TR("_编辑中_%1.pdf").arg(QDateTime::currentMSecsSinceEpoch()));
    }

    pw::ReplaceOptions opts;
    opts.bold = selFont_.bold;
    opts.italic = selFont_.italic;
    opts.colorHex = selFont_.colorHex.toStdString();

    QVector<int> todo;
    for (int i = 0; i < selFontBlocks_.size(); ++i) {
        if (!selFontBlocks_.at(i).text.trimmed().isEmpty()) todo.append(i);
    }
    if (todo.isEmpty()) return;

    const int savedScroll = viewer_->verticalScrollValue();
    QApplication::setOverrideCursor(Qt::WaitCursor);
    QString input = selFontBase_;
    QStringList temps;
    pw::Status st;
    bool failed = false;
    for (int n = 0; n < todo.size(); ++n) {
        const SelectionRun& b = selFontBlocks_.at(todo.at(n));
        const bool last = (n == todo.size() - 1);
        const QString dest =
            last ? target
                 : QDir(QDir::tempPath())
                       .filePath(QStringLiteral("jianxpdf-font-%1-%2.pdf")
                                     .arg(QCoreApplication::applicationPid())
                                     .arg(n));
        if (!last) temps << dest;
        pw::RectD rect;
        rect.x0 = b.rect.left();
        rect.y0 = b.rect.top();
        rect.x1 = b.rect.right();
        rect.y1 = b.rect.bottom();
        // 没指定字号就按这一行原来的字号重排：用框高乘系数会越改越小
        opts.fontSize = selFont_.sizePt > 0 ? selFont_.sizePt : b.size;
        st = backend->replaceTextAt(pw::fsPath(input.toUtf8().toStdString()),
                                    pw::fsPath(dest.toUtf8().toStdString()), b.page - 1, rect,
                                    b.text.toStdString(), opts);
        if (!st.ok()) {
            failed = true;
            break;
        }
        input = dest;
    }
    QApplication::restoreOverrideCursor();
    for (const QString& tmp : temps) QFile::remove(tmp);
    if (failed) {
        if (inPlace) QFile::remove(target);
        showMessageBox(this, TR("没改成"), QString::fromStdString(st.toString()));
        appendLog(TR("改字体失败: ") + QString::fromStdString(st.toString()));
        return;
    }

    if (inPlace) {
        if (viewer_ != nullptr) viewer_->closeDocument();
        const bool removed = QFile::remove(output);
        if (!QFile::rename(target, output)) {
            appendLog(TR("换名失败（旧件删除%1），结果留在: %2")
                          .arg(removed ? TR("成功") : TR("没成功"))
                          .arg(target));
            return;
        }
    }

    QStringList marks;
    if (selFont_.bold) marks << TR("加粗");
    if (selFont_.italic) marks << TR("斜体");
    if (!selFont_.colorHex.isEmpty()) marks << TR("颜色 %1").arg(selFont_.colorHex);
    if (selFont_.sizePt > 0.0) marks << TR("%1 磅").arg(selFont_.sizePt);
    if (marks.isEmpty()) marks << TR("原来这样");
    appendLog(TR("选中 %1 行改成：%2 -> %3")
                  .arg(todo.size())
                  .arg(marks.join(TR("、")))
                  .arg(QFileInfo(output).fileName()));

    QRectF box;
    for (const SelectionRun& b : selFontBlocks_) {
        if (b.page != selFontPage_) continue;
        box = box.isNull() ? b.rect : box.united(b.rect);
    }
    reloadAfterInline(output, selFontPage_, savedScroll);
    // 写完之后把同一段重新选上：用户可以接着调下一项（加粗完了再调颜色）
    viewer_->selectRect(selFontPage_, box);
}

void MainWindow::applyInlineEdits(const QVector<QPair<int, QRectF>>& areas, const QString& prefill) {
    const int action = inlineAction_;
    // 不是就地编辑在等框选（可能是某个编辑窗口的框选），或压根没有区域
    if (action == 0 || viewer_ == nullptr || areas.isEmpty()) return;
    inlineAction_ = 0;
    viewer_->setSelectMode(false);

    const int page = areas.first().first;
    const QString source = viewer_->currentPath();
    if (source.isEmpty()) return;
    // 重载之后要回到同一处：先把当前滚动位置记下来（closeDocument 会把滚动条归零）
    const int savedScroll = viewer_->verticalScrollValue();

    pw::RectD area;
    area.x0 = areas.first().second.left();
    area.y0 = areas.first().second.top();
    area.x1 = areas.first().second.right();
    area.y1 = areas.first().second.bottom();
    if (area.empty()) {
        appendLog(TR("框太小了，什么也没改"));
        return;
    }

    const QString output = inlineOutputPath(source);
    // 结果就写回当前文件时（已经叫 xxx_已编辑.pdf），先落临时文件再换名：
    // MuPDF 一边读输入一边截断同名输出会把源文件写坏。
    const bool inPlace = QFileInfo(output).absoluteFilePath() == QFileInfo(source).absoluteFilePath();
    const QFileInfo outInfo(output);
    QString target = output;
    if (inPlace) {
        target = QDir(outInfo.absolutePath())
                     .filePath(outInfo.completeBaseName() +
                               TR("_编辑中_%1.pdf")
                                   .arg(QDateTime::currentMSecsSinceEpoch()));
    }

    auto backend = converter_->pdfBackend();
    if (backend == nullptr) return;

    QApplication::setOverrideCursor(Qt::WaitCursor);
    pw::Status st;
    bool ran = true;
    switch (action) {
        case InlineHighlight:
        case InlineUnderline:
        case InlineStrikeOut:
        case InlineSquiggly: {
            // 选中一段文字时 areas 是"每行一块"：每块一条批注，多行高亮就贴着每一行，
            // 而不是盖一个大方块把行间空白也涂了。拖框时 areas 只有一块，等于原来的行为。
            const pw::AnnotKind kind = action == InlineHighlight    ? pw::AnnotKind::Highlight
                                       : action == InlineUnderline  ? pw::AnnotKind::Underline
                                       : action == InlineStrikeOut  ? pw::AnnotKind::StrikeOut
                                                                    : pw::AnnotKind::Squiggly;
            std::vector<pw::AnnotSpec> specs;
            specs.reserve(static_cast<std::size_t>(areas.size()));
            for (const QPair<int, QRectF>& item : areas) {
                if (item.second.width() < 0.5 || item.second.height() < 0.5) continue;
                pw::AnnotSpec spec;
                spec.kind = kind;
                spec.page = item.first - 1;
                spec.rect.x0 = item.second.left();
                spec.rect.y0 = item.second.top();
                spec.rect.x1 = item.second.right();
                spec.rect.y1 = item.second.bottom();
                spec.opacity = action == InlineHighlight ? 0.55 : 1.0;
                specs.push_back(spec);
            }
            if (specs.empty()) {
                ran = false;
                break;
            }
            st = backend->annotate(pw::fsPath(source.toUtf8().toStdString()),
                                   pw::fsPath(target.toUtf8().toStdString()), specs);
            break;
        }
        case InlineInk: {
            pw::AnnotSpec spec;
            spec.kind = pw::AnnotKind::Ink;
            spec.page = page - 1;
            spec.rect = area;
            std::vector<pw::PointD> pts;
            const int steps = 6;
            for (int i = 0; i <= steps; ++i) {
                pw::PointD pt;
                pt.x = spec.rect.x0 + spec.rect.width() * i / steps;
                pt.y = spec.rect.y0 + spec.rect.height() * (i % 2 == 0 ? 0.75 : 0.25);
                pts.push_back(pt);
            }
            spec.inkPaths.push_back(pts);
            std::vector<pw::AnnotSpec> specs{spec};
            st = backend->annotate(pw::fsPath(source.toUtf8().toStdString()),
                                   pw::fsPath(target.toUtf8().toStdString()), specs);
            break;
        }
        case InlineFreeText:
        case InlineNote: {
            const QString body = QInputDialog::getMultiLineText(
                this, action == InlineFreeText ? TR("文本框内容") : TR("便签内容"),
                TR("写在这块区域里的文字："), QString());
            if (body.isEmpty()) {
                ran = false;  // 取消
                break;
            }
            pw::AnnotSpec spec;
            spec.kind = action == InlineFreeText ? pw::AnnotKind::FreeText : pw::AnnotKind::Note;
            spec.page = page - 1;
            spec.rect = area;
            spec.text = body.toStdString();
            std::vector<pw::AnnotSpec> specs{spec};
            st = backend->annotate(pw::fsPath(source.toUtf8().toStdString()),
                                   pw::fsPath(target.toUtf8().toStdString()), specs);
            break;
        }
        case InlineLink: {
            const QString uri = QInputDialog::getText(
                this, TR("超链接目标"),
                TR("网址（https://…）或者要跳到的页码（第3页）："), QLineEdit::Normal,
                QStringLiteral("https://"));
            if (uri.trimmed().isEmpty()) {
                ran = false;
                break;
            }
            pw::LinkSpec spec;
            spec.page = page - 1;
            spec.rect = area;
            spec.uri = uri.trimmed().toStdString();
            st = backend->addLink(pw::fsPath(source.toUtf8().toStdString()),
                                  pw::fsPath(target.toUtf8().toStdString()), spec);
            break;
        }
        case InlineReplaceText:
        case InlineDeleteText: {
            // 选区给的原文最准（就是用户圈住的那几个字）；拖框路径下才退回 core 的 textInRect
            QString oldText = prefill;
            if (oldText.isEmpty()) {
                auto got = backend->textInRect(pw::fsPath(source.toUtf8().toStdString()), page - 1, area);
                if (got.ok()) oldText = QString::fromStdString(got.value());
            }
            oldText.replace('\n', ' ').replace('\r', ' ').replace(QStringLiteral("  "), QStringLiteral(" "));
            oldText = oldText.trimmed();
            if (oldText.isEmpty()) {
                ran = false;
                QApplication::restoreOverrideCursor();
                showMessageBox(this, TR("框里没有文字"),
                               TR("这块区域取不到文字（可能是图片或扫描页）。")
                                   + TR("扫描页要先做 OCR；按整词替换可以用「查找替换…」。"));
                return;
            }
            QString newText = oldText;
            if (action == InlineReplaceText) {
                if (inlineTextForTestSet_) {
                    newText = inlineTextForTest_;
                } else {
                    newText = QInputDialog::getText(
                        this, TR("改这里的文字"),
                        TR("原文已经带出来了（只改这一块，别处的同名文字不动）："),
                        QLineEdit::Normal, oldText);
                    if (newText.isNull() || newText.isEmpty()) {
                        ran = false;
                        break;
                    }
                }
            }
            pw::ReplaceOptions opts;
            opts.deleteOnly = action == InlineDeleteText;
            // 选区跨了几行：整块盖掉，但字号仍按第一行取，别让一行字被拉到整段那么高
            pw::RectD writeArea = area;
            for (const QPair<int, QRectF>& item : areas) {
                if (item.first != page) continue;
                writeArea.x0 = qMin(writeArea.x0, item.second.left());
                writeArea.y0 = qMin(writeArea.y0, item.second.top());
                writeArea.x1 = qMax(writeArea.x1, item.second.right());
                writeArea.y1 = qMax(writeArea.y1, item.second.bottom());
            }
            if (areas.size() > 1) opts.fontSize = area.height() * 0.82;
            // 按矩形写回，不整篇搜 oldText：同一句在文档里出现多次时，全篇替换会把别处一起改掉；
            // textInRect 取出来的文本带换行时也可能根本搜不到（原来的"改了没反应"就是这个）。
            st = backend->replaceTextAt(pw::fsPath(source.toUtf8().toStdString()),
                                        pw::fsPath(target.toUtf8().toStdString()), page - 1,
                                        writeArea, newText.toStdString(), opts);
            break;
        }
        case InlineAddText: {
            QString body = inlineTextForTestSet_ ? inlineTextForTest_
                                                 : QInputDialog::getText(
                                                       this, TR("在这里加文字"),
                                                       TR("框就是文字落的位置（框高定字号，字太长会自动缩，不压扁）："),
                                                       QLineEdit::Normal, QString());
            if (body.isEmpty()) {
                ran = false;
                break;
            }
            pw::ReplaceOptions opts;
            st = backend->addTextAt(pw::fsPath(source.toUtf8().toStdString()),
                                    pw::fsPath(target.toUtf8().toStdString()), page - 1, area,
                                    body.toStdString(), opts);
            break;
        }
        case InlineReplaceImage: {
            const QString img = QFileDialog::getOpenFileName(
                this, TR("选一张替换图片"), QString(),
                TR("图片 (*.png *.jpg *.jpeg *.bmp *.tif *.tiff)"));
            if (img.isEmpty()) {
                ran = false;
                break;
            }
            st = backend->replaceImage(pw::fsPath(source.toUtf8().toStdString()),
                                       pw::fsPath(target.toUtf8().toStdString()), page - 1, area,
                                       pw::fsPath(img.toUtf8().toStdString()));
            break;
        }
        default:
            ran = false;
            break;
    }
    QApplication::restoreOverrideCursor();

    if (!ran) return;
    if (!st.ok()) {
        if (inPlace) QFile::remove(target);
        showMessageBox(this, TR("没改成"), QString::fromStdString(st.toString()));
        appendLog(TR("就地编辑失败: ") + QString::fromStdString(st.toString()));
        return;
    }

    if (inPlace) {
        // 原地更新：预览此刻还打开着这个文件（MuPDF 的 document 握着文件句柄），
        // 不先放掉它，Windows 上的 remove / rename 会因为文件被占用而失败。
        if (viewer_ != nullptr) viewer_->closeDocument();
        const bool removed = QFile::remove(output);
        if (!QFile::rename(target, output)) {
            appendLog(TR("换名失败（旧件删除%1），结果留在: %2")
                          .arg(removed ? TR("成功") : TR("没成功"))
                          .arg(target));
            return;
        }
    }

    appendLog(TR("已在预览里改好「%1」（第 %2 页）-> %3")
                  .arg(inlineActionName(action))
                  .arg(page)
                  .arg(QFileInfo(output).fileName()));
    reloadAfterInline(output, page, savedScroll);
}

QString MainWindow::runPreviewTextEdit(int page, const QRectF& rect, const QString& text,
                                       bool deleteOnly, double fontSize, bool backdrop,
                                       const QString& what) {
    if (viewer_ == nullptr) return QString();
    const QString source = viewer_->currentPath();
    if (source.isEmpty()) {
        appendLog(TR("预览里还没有打开的 PDF，先双击一个 PDF 再改"));
        return QString();
    }
    if (rect.width() < 1.0 || rect.height() < 1.0) {
        appendLog(TR("框太小了，什么也没改"));
        return QString();
    }
    auto backend = converter_ ? converter_->pdfBackend() : nullptr;
    if (backend == nullptr) return QString();
    // 重载之后要回到同一处：滚动位置先记下（不是只按页码跳回页顶）
    const int savedScroll = viewer_->verticalScrollValue();

    pw::RectD area;
    area.x0 = rect.left();
    area.y0 = rect.top();
    area.x1 = rect.right();
    area.y1 = rect.bottom();

    const QString output = inlineOutputPath(source);
    const bool inPlace = QFileInfo(output).absoluteFilePath() == QFileInfo(source).absoluteFilePath();
    const QFileInfo outInfo(output);
    QString target = output;
    if (inPlace) {
        target = QDir(outInfo.absolutePath())
                     .filePath(outInfo.completeBaseName() +
                               TR("_编辑中_%1.pdf").arg(QDateTime::currentMSecsSinceEpoch()));
    }

    pw::ReplaceOptions opts;
    opts.deleteOnly = deleteOnly;
    opts.fontSize = fontSize;

    QApplication::setOverrideCursor(Qt::WaitCursor);
    pw::Status st = backdrop
                        ? backend->replaceTextAt(pw::fsPath(source.toUtf8().toStdString()),
                                                 pw::fsPath(target.toUtf8().toStdString()),
                                                 page - 1, area, text.toStdString(), opts)
                        : backend->addTextAt(pw::fsPath(source.toUtf8().toStdString()),
                                             pw::fsPath(target.toUtf8().toStdString()), page - 1,
                                             area, text.toStdString(), opts);
    QApplication::restoreOverrideCursor();

    if (!st.ok()) {
        if (inPlace) QFile::remove(target);
        showMessageBox(this, TR("没改成"), QString::fromStdString(st.toString()));
        appendLog(TR("就地编辑失败: ") + QString::fromStdString(st.toString()));
        return QString();
    }
    if (inPlace) {
        // 先把预览放掉再换名：MuPDF 的 document 握着文件句柄，Windows 上删不掉也改不了名
        if (viewer_ != nullptr) viewer_->closeDocument();
        const bool removed = QFile::remove(output);
        if (!QFile::rename(target, output)) {
            appendLog(TR("换名失败（旧件删除%1），结果留在: %2")
                          .arg(removed ? TR("成功") : TR("没成功"))
                          .arg(target));
            return QString();
        }
    }

    appendLog(TR("已在预览里%1（第 %2 页）-> %3").arg(what).arg(page).arg(QFileInfo(output).fileName()));
    reloadAfterInline(output, page, savedScroll);
    return output;
}

QString MainWindow::previewReplaceText(int page, const QRectF& rect, const QString& text,
                                       bool deleteOnly) {
    return runPreviewTextEdit(page, rect, text, deleteOnly, 0.0, true,
                              deleteOnly ? TR("删掉这块文字") : TR("改好这块文字"));
}

QString MainWindow::previewAddText(int page, const QRectF& rect, const QString& text, double fontSize) {
    return runPreviewTextEdit(page, rect, text, false, fontSize, false, TR("加了文字"));
}

void MainWindow::previewInlineEditForTest(int action, int page, const QRectF& rect,
                                          const QString& text) {
    inlineTextForTest_ = text;
    inlineTextForTestSet_ = true;
    inlineAction_ = action;
    // 预览里已经有选区：和右键菜单点动作走同一条分支（"用选中范围"），不弹输入框
    if (viewer_ != nullptr && viewer_->hasSelection() && actionWorksOnSelection(action)) {
        applyInlineEditSelection(action);
    } else {
        applyInlineEdit(page, rect);
    }
    inlineTextForTestSet_ = false;
    inlineTextForTest_ = QString();
    inlineAction_ = 0;
}

QString MainWindow::inlineOutputPath(const QString& source) {
    const QFileInfo info(source);
    const QString stem = info.completeBaseName();
    // 已经叫 xxx_已编辑.pdf：继续改同一个（走临时文件换名，不会写坏）
    if (stem.endsWith(TR("_已编辑"))) return info.absoluteFilePath();
    return QDir(info.absolutePath()).filePath(stem + TR("_已编辑.pdf"));
}

void MainWindow::reloadAfterInline(const QString& output, int page, int scrollValue) {
    if (viewer_ == nullptr) return;
    QString error;
    if (!viewer_->openDocument(output, &error)) {
        appendLog(TR("刷新预览失败: ") + error);
        return;
    }
    // 重载会把滚动条归零：先按页跳回去，再按改之前记下的滚动值还原到同一处（不是只回页顶）
    if (page > 1) viewer_->showPage(page);
    if (scrollValue >= 0) viewer_->setVerticalScrollValue(scrollValue);
    // 书签面板跟着换到新文件，免得对着旧文档的目录继续改
    refreshBookmarkTree(output);
    // 结果文件补进待处理列表，后面合并/拆分可以直接选它
    addPathsToFileList(QStringList{output});
}

// 批注草稿保存：关掉预览 → QSaveFile 原子替换 → 重新打开目标文件。
// 不关预览的话，Windows 上 MuPDF 还占着目标文件，替换会失败。
bool MainWindow::writeAnnotDraftTo(const QString& target, QString* error) {
    if (error != nullptr) error->clear();
    if (!hasUnsavedAnnotations()) return true;
    if (target.isEmpty()) {
        if (error != nullptr) *error = TR("没有保存目标");
        return false;
    }

    QFile in(annotDraftPath_);
    if (!in.open(QIODevice::ReadOnly)) {
        if (error != nullptr) *error = in.errorString();
        return false;
    }
    const QByteArray data = in.readAll();
    in.close();
    if (data.isEmpty()) {
        if (error != nullptr) *error = TR("批注草稿为空");
        return false;
    }

    const int page = viewer_ != nullptr ? viewer_->currentPage() : 1;
    const int scroll = viewer_ != nullptr ? viewer_->verticalScrollValue() : -1;
    if (viewer_ != nullptr) viewer_->closeDocument();

    QString why;
    {
        QSaveFile out(target);
        if (!out.open(QIODevice::WriteOnly)) {
            why = out.errorString();
        } else if (out.write(data) != data.size()) {
            why = out.errorString();
        } else if (!out.commit()) {
            why = out.errorString();
        }
    }
    if (!why.isEmpty()) {
        // 没写成就把草稿重新显示出来，别让用户对着空白预览
        if (viewer_ != nullptr && !annotDraftPath_.isEmpty()) {
            QString reopen;
            viewer_->openDocument(annotDraftPath_, &reopen);
        }
        if (error != nullptr) *error = why;
        return false;
    }

    const QString saved = target;
    const QString draft = annotDraftPath_;
    annotDraftPath_.clear();
    annotBasePath_.clear();
    QFile::remove(draft);

    if (viewer_ != nullptr) {
        QString err;
        if (!viewer_->openDocument(saved, &err)) {
            appendLog(TR("保存后刷新预览失败: ") + err);
        } else {
            if (page > 1) viewer_->showPage(page);
            if (scroll >= 0) viewer_->setVerticalScrollValue(scroll);
        }
    }
    refreshBookmarkTree(saved);
    // 批注窗口可能还开着：把它的源换成刚保存的文件，否则下一条会往已删除的草稿上写
    if (auto* annotDialog = qobject_cast<AnnotDialog*>(editDialog_.data())) {
        annotDialog->resetSource(saved);
    }
    appendLog(TR("已保存批注 -> %1").arg(saved));
    return true;
}

bool MainWindow::saveDocument() {
    if (!hasUnsavedAnnotations()) {
        statusBar()->showMessage(TR("没有需要保存的改动"), 3000);
        return true;
    }
    if (annotBasePath_.isEmpty()) {
        saveDocumentAs();
        return !hasUnsavedAnnotations();
    }
    const QString target = annotBasePath_;
    QString error;
    if (!writeAnnotDraftTo(target, &error)) {
        QMessageBox::warning(this, TR("保存失败"), error);
        return false;
    }
    statusBar()->showMessage(TR("已保存: %1").arg(QFileInfo(target).fileName()), 4000);
    return true;
}

void MainWindow::saveDocumentAs() {
    QString suggested = annotBasePath_;
    if (suggested.isEmpty() && viewer_ != nullptr) suggested = viewer_->currentPath();
    if (suggested.isEmpty()) {
        QMessageBox::information(this, TR("没有可保存的文档"),
                                 TR("先在预览里打开一个 PDF，或用「添加文件…」加一个。"));
        return;
    }
    QString out = QFileDialog::getSaveFileName(this, TR("另存为"), suggested,
                                               QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;
    if (QFileInfo(out).suffix().isEmpty()) out += QStringLiteral(".pdf");

    if (hasUnsavedAnnotations()) {
        QString error;
        if (!writeAnnotDraftTo(out, &error)) {
            QMessageBox::warning(this, TR("另存为失败"), error);
            return;
        }
        statusBar()->showMessage(TR("已另存为: %1").arg(QFileInfo(out).fileName()), 4000);
        return;
    }

    // 没有未保存的批注：也允许把当前预览原样复制一份
    const QString current = viewer_ != nullptr ? viewer_->currentPath() : QString();
    if (current.isEmpty()) return;
    if (QFileInfo(current).absoluteFilePath() == QFileInfo(out).absoluteFilePath()) return;
    if (!QFile::copy(current, out)) {
        QMessageBox::warning(this, TR("另存为失败"), TR("复制文件失败：%1").arg(out));
        return;
    }
    appendLog(TR("已另存为 -> %1").arg(out));
    statusBar()->showMessage(TR("已另存为: %1").arg(QFileInfo(out).fileName()), 4000);
}

void MainWindow::discardAnnotDraft() {
    if (annotDraftPath_.isEmpty()) return;
    const QString base = annotBasePath_;
    const QString draft = annotDraftPath_;
    annotDraftPath_.clear();
    annotBasePath_.clear();
    QFile::remove(draft);
    if (viewer_ != nullptr && !base.isEmpty()) {
        QString error;
        if (!viewer_->openDocument(base, &error)) {
            appendLog(TR("恢复原文档失败: ") + error);
            viewer_->closeDocument();
        }
        refreshBookmarkTree(base);
    }
    if (auto* annotDialog = qobject_cast<AnnotDialog*>(editDialog_.data())) {
        annotDialog->resetSource(base);
    }
}

bool MainWindow::maybeSaveAnnotations() {
    if (!hasUnsavedAnnotations()) return true;
    const auto ret = QMessageBox::warning(
        this, TR("有未保存的批注"),
        TR("当前文档里的批注改动还没有保存。\n要先保存再继续吗？"),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (ret == QMessageBox::Cancel) return false;
    if (ret == QMessageBox::Discard) {
        discardAnnotDraft();
        return true;
    }
    return saveDocument();
}

// 批注窗口每加一条都会走到这里：记草稿、立刻在预览里显示、原草稿删掉
void MainWindow::onAnnotAdded(const QString& saveTarget, const QString& output, int page) {
    if (annotBasePath_.isEmpty()) annotBasePath_ = saveTarget;
    const QString old = annotDraftPath_;
    annotDraftPath_ = output;

    if (viewer_ != nullptr && viewer_->currentPath() != output) {
        const int scroll = viewer_->verticalScrollValue();
        QString error;
        if (!viewer_->openDocument(output, &error)) {
            appendLog(TR("刷新预览失败: ") + error);
        } else {
            if (page > 1) viewer_->showPage(page);
            if (scroll >= 0) viewer_->setVerticalScrollValue(scroll);
            refreshBookmarkTree(output);
        }
    }
    if (!old.isEmpty() && old != output) QFile::remove(old);
    statusBar()->showMessage(TR("批注已加入草稿（未保存），按 Ctrl+S 保存"), 5000);
}

void MainWindow::addBookmarkHere(int page) {
    if (bookmarkTree_ == nullptr || viewer_ == nullptr) return;
    if (bookmarkPath_.isEmpty()) {
        appendLog(TR("先预览一个 PDF，再往它的目录里加条目"));
        return;
    }

    auto* item = new QTreeWidgetItem();
    const QString title = TR("第 %1 页").arg(page);
    item->setText(0, title);
    item->setText(1, QString::number(page));
    item->setToolTip(0, title);
    item->setToolTip(1, TR("跳到第 %1 页").arg(page));
    item->setData(0, Qt::UserRole, page);
    bookmarkTree_->addTopLevelItem(item);
    bookmarkTree_->setCurrentItem(item);
    bookmarkTree_->scrollToItem(item);
    appendLog(TR("已在书签面板加了一条「%1」；要改名点「修改」，改完点「应用」写回 PDF")
                  .arg(title));
}

void MainWindow::createMenus() {
    // ---- 文件 ----
    auto* fileMenu = menuBar()->addMenu(TR("文件(&F)"));
    fileMenu->addAction(TR("添加文件…"), QKeySequence::Open, this, &MainWindow::addFiles);
    fileMenu->addAction(TR("移除选中"), this, &MainWindow::removeSelected);
    fileMenu->addAction(TR("清空列表"), this, &MainWindow::clearFiles);
    fileMenu->addSeparator();
    // 批注先落在临时草稿里，Ctrl+S 才写回当前文档；另存为可以换个文件
    if (auto* saveAct = fileMenu->addAction(TR("保存"), QKeySequence::Save, this,
                                            &MainWindow::saveDocument)) {
        // 批注窗口是非模态的，焦点在它上面时 Ctrl+S 也要能保存
        saveAct->setShortcutContext(Qt::ApplicationShortcut);
    }
    if (auto* saveAsAct = fileMenu->addAction(TR("另存为…"), QKeySequence::SaveAs, this,
                                              &MainWindow::saveDocumentAs)) {
        saveAsAct->setShortcutContext(Qt::ApplicationShortcut);
    }
    fileMenu->addSeparator();
    // 打印放在「文件」里，快捷键沿用系统的 Ctrl+P；能力与预览都在打印窗口里
    fileMenu->addAction(TR("打印…"), QKeySequence::Print, this, &MainWindow::printPdf);
    fileMenu->addSeparator();
    fileMenu->addAction(TR("退出"), QKeySequence::Quit, this, &QWidget::close);

    // ---- 转换 ----
    auto* convertMenu = menuBar()->addMenu(TR("转换(&C)"));
    convertMenu->addAction(TR("开始转换…"), QKeySequence(QStringLiteral("Ctrl+Return")), this,
                           &MainWindow::startConversion);

    // ---- PDF 工具 ----
    // 页面级操作在前，文档级操作在后（中间隔一条线），六项各开一个独立窗口
    auto* pdfMenu = menuBar()->addMenu(TR("PDF 工具(&P)"));
    pdfMenu->addAction(TR("合并 PDF…"), this, &MainWindow::mergePdfs);
    pdfMenu->addAction(TR("拆分 PDF…"), this, &MainWindow::splitPdf);
    pdfMenu->addAction(TR("抽取页面…"), this, &MainWindow::extractPages);
    pdfMenu->addAction(TR("页面编辑…"), this, &MainWindow::editPages);
    pdfMenu->addSeparator();
    pdfMenu->addAction(TR("元数据…"), this, &MainWindow::openMetadata);
    pdfMenu->addAction(TR("加密 / 解密…"), this, &MainWindow::openSecurity);
    pdfMenu->addAction(TR("数字签名…"), this, &MainWindow::openSignature);
    // 手写签名和数字签名挨着放：前者是外观（贴手写图），后者是证书，常配合使用
    pdfMenu->addAction(TR("手写签名…"), this, &MainWindow::openSignImage);
    pdfMenu->addAction(TR("压缩…"), this, &MainWindow::openCompress);
    pdfMenu->addAction(TR("水印…"), this, &MainWindow::openWatermark);
    pdfMenu->addAction(TR("红敏脱敏…"), this, &MainWindow::openRedact);
    pdfMenu->addAction(TR("图片转 PDF…"), this, &MainWindow::openImageToPdf);
    pdfMenu->addAction(TR("OCR 文字识别…"), this, &MainWindow::openOcr);

    // ---- 批量：九类 PDF 操作 + 批量转换（Word/文档 ⇄ PDF），各开一个批量窗口 ----
    auto* batchMenu = menuBar()->addMenu(TR("批量(&B)"));
    batchMenu->setObjectName(QStringLiteral("menuBatch"));
    batchMenu->addAction(TR("批量转换…"), this,
                         [this] { openBatch(static_cast<int>(BatchOp::Convert)); });
    batchMenu->addSeparator();
    batchMenu->addAction(TR("批量拆分 PDF…"), this,
                         [this] { openBatch(static_cast<int>(BatchOp::Split)); });
    batchMenu->addAction(TR("批量抽取页面…"), this,
                         [this] { openBatch(static_cast<int>(BatchOp::Extract)); });
    batchMenu->addAction(TR("批量元数据…"), this,
                         [this] { openBatch(static_cast<int>(BatchOp::Metadata)); });
    batchMenu->addAction(TR("批量加密 / 解密…"), this,
                         [this] { openBatch(static_cast<int>(BatchOp::Security)); });
    batchMenu->addAction(TR("批量压缩…"), this,
                         [this] { openBatch(static_cast<int>(BatchOp::Compress)); });
    batchMenu->addAction(TR("批量水印…"), this,
                         [this] { openBatch(static_cast<int>(BatchOp::Watermark)); });
    batchMenu->addAction(TR("批量红敏脱敏…"), this,
                         [this] { openBatch(static_cast<int>(BatchOp::Redact)); });
    batchMenu->addAction(TR("批量 OCR 文字识别…"), this,
                         [this] { openBatch(static_cast<int>(BatchOp::Ocr)); });

    // ---- 编辑与批注 ----
    // 五项各开一个窗口；改文字/图片拆成"文字"和"图片"两条路径，由同一个入口选择
    auto* editMenu = menuBar()->addMenu(TR("编辑与批注(&E)"));
    editMenu->setObjectName(QStringLiteral("menuEditAnnot"));
    editMenu->addAction(TR("修改文字、图片…"), this, &MainWindow::openTextImage);
    editMenu->addAction(TR("注释批注…"), this, &MainWindow::openAnnot);
    editMenu->addAction(TR("批注管理…"), this, &MainWindow::openAnnotManager);
    editMenu->addAction(TR("添加超链接…"), this, &MainWindow::openLink);
    editMenu->addAction(TR("查找替换…"), this, &MainWindow::openFindReplace);
    editMenu->addAction(TR("表单处理…"), this, &MainWindow::openForm);
    editMenu->addSeparator();
    // 不进窗口、直接在页面上框一下就改：和预览右键同一个菜单
    editMenu->addAction(TR("在预览上直接编辑（右键）…"), this, [this] {
        showPreviewMenu(viewer_ != nullptr ? viewer_->currentPage() : 1, QCursor::pos());
    });

    // ---- 视图：多级菜单，文件列表（显示/隐藏 + 靠左/靠右）+ 日志窗口（显示/隐藏）+ 缩放 ----
    auto* viewMenu = menuBar()->addMenu(TR("视图(&V)"));

    auto* fileListMenu = viewMenu->addMenu(TR("文件列表"));
    fileListMenu->setObjectName(QStringLiteral("menuFileList"));

    fileVisibleGroup_ = new QActionGroup(this);
    fileVisibleGroup_->setExclusive(true);

    // 显隐两项互斥，跟日志窗口同一套写法；dock 自带的关闭按钮也会把勾选同步过来
    showFilesAct_ = fileListMenu->addAction(TR("显示文件列表"));
    showFilesAct_->setObjectName(QStringLiteral("fileShowAction"));
    showFilesAct_->setCheckable(true);
    showFilesAct_->setChecked(true);
    showFilesAct_->setActionGroup(fileVisibleGroup_);
    connect(showFilesAct_, &QAction::triggered, this, [this] { showFileList(true); });

    hideFilesAct_ = fileListMenu->addAction(TR("隐藏文件列表"));
    hideFilesAct_->setObjectName(QStringLiteral("fileHideAction"));
    hideFilesAct_->setCheckable(true);
    hideFilesAct_->setActionGroup(fileVisibleGroup_);
    connect(hideFilesAct_, &QAction::triggered, this, [this] { showFileList(false); });

    fileListMenu->addSeparator();

    dockSideGroup_ = new QActionGroup(this);
    dockSideGroup_->setExclusive(true);

    auto* leftAct = fileListMenu->addAction(TR("靠左"));
    leftAct->setObjectName(QStringLiteral("dockLeftAction"));
    leftAct->setCheckable(true);
    leftAct->setChecked(true);
    leftAct->setActionGroup(dockSideGroup_);
    dockLeftAct_ = leftAct;
    connect(leftAct, &QAction::triggered, this, [this] { dockFileList(false); });

    auto* rightAct = fileListMenu->addAction(TR("靠右"));
    rightAct->setObjectName(QStringLiteral("dockRightAction"));
    rightAct->setCheckable(true);
    rightAct->setActionGroup(dockSideGroup_);
    dockRightAct_ = rightAct;
    connect(rightAct, &QAction::triggered, this, [this] { dockFileList(true); });

    auto* logMenu = viewMenu->addMenu(TR("日志窗口"));
    logMenu->setObjectName(QStringLiteral("menuLogWindow"));
    logGroup_ = new QActionGroup(this);
    logGroup_->setExclusive(true);

    logShowAct_ = logMenu->addAction(TR("显示"));
    logShowAct_->setObjectName(QStringLiteral("logShowAction"));
    logShowAct_->setCheckable(true);
    logShowAct_->setChecked(true);
    logShowAct_->setActionGroup(logGroup_);
    connect(logShowAct_, &QAction::triggered, this, [this] { setLogVisible(true); });

    logHideAct_ = logMenu->addAction(TR("隐藏"));
    logHideAct_->setObjectName(QStringLiteral("logHideAction"));
    logHideAct_->setCheckable(true);
    logHideAct_->setActionGroup(logGroup_);
    connect(logHideAct_, &QAction::triggered, this, [this] { setLogVisible(false); });

    // 书签 / 目录面板：跟日志窗口同一套两级写法（显示 / 隐藏 互斥）
    auto* bookmarkMenu = viewMenu->addMenu(TR("书签目录"));
    bookmarkMenu->setObjectName(QStringLiteral("menuBookmark"));
    bookmarkGroup_ = new QActionGroup(this);
    bookmarkGroup_->setExclusive(true);

    bookmarkShowAct_ = bookmarkMenu->addAction(TR("显示书签目录"));
    bookmarkShowAct_->setObjectName(QStringLiteral("bookmarkShowAction"));
    bookmarkShowAct_->setCheckable(true);
    bookmarkShowAct_->setChecked(true);
    bookmarkShowAct_->setActionGroup(bookmarkGroup_);
    connect(bookmarkShowAct_, &QAction::triggered, this, [this] { setBookmarksVisible(true); });

    bookmarkHideAct_ = bookmarkMenu->addAction(TR("隐藏书签目录"));
    bookmarkHideAct_->setObjectName(QStringLiteral("bookmarkHideAction"));
    bookmarkHideAct_->setCheckable(true);
    bookmarkHideAct_->setActionGroup(bookmarkGroup_);
    connect(bookmarkHideAct_, &QAction::triggered, this, [this] { setBookmarksVisible(false); });

    // 缩放：导航按钮已经挪到预览区右下角，这里留键盘/菜单入口，并保留"适应宽度 / 适应窗口"
    auto* zoomMenu = viewMenu->addMenu(TR("缩放"));
    zoomMenu->setObjectName(QStringLiteral("menuZoom"));
    auto* zoomInAct = zoomMenu->addAction(TR("放大一档"));
    zoomInAct->setObjectName(QStringLiteral("zoomInAction"));
    zoomInAct->setShortcuts({QKeySequence::ZoomIn, QKeySequence(QStringLiteral("Ctrl+="))});
    connect(zoomInAct, &QAction::triggered, this, [this] { viewer_->zoomIn(); });
    auto* zoomOutAct = zoomMenu->addAction(TR("缩小一档"));
    zoomOutAct->setObjectName(QStringLiteral("zoomOutAction"));
    zoomOutAct->setShortcut(QKeySequence::ZoomOut);
    connect(zoomOutAct, &QAction::triggered, this, [this] { viewer_->zoomOut(); });
    zoomMenu->addSeparator();
    auto* fitWidthAct = zoomMenu->addAction(TR("适应宽度"));
    fitWidthAct->setObjectName(QStringLiteral("fitWidthAction"));
    fitWidthAct->setShortcut(QKeySequence(QStringLiteral("Ctrl+1")));
    connect(fitWidthAct, &QAction::triggered, this, [this] { viewer_->fitWidth(); });
    auto* fitPageAct = zoomMenu->addAction(TR("适应窗口"));
    fitPageAct->setObjectName(QStringLiteral("fitPageAction"));
    fitPageAct->setShortcut(QKeySequence(QStringLiteral("Ctrl+0")));
    connect(fitPageAct, &QAction::triggered, this, [this] { viewer_->fitPage(); });
    auto* actualAct = zoomMenu->addAction(TR("实际大小（100%）"));
    actualAct->setObjectName(QStringLiteral("actualSizeAction"));
    actualAct->setShortcut(QKeySequence(QStringLiteral("Ctrl+Alt+0")));
    connect(actualAct, &QAction::triggered, this, [this] { viewer_->setZoom(1.0); });

    // 页面布局：预览一屏显示几页（单页竖排 / 双页并排 / 四页 2×2）。
    // 和右下角导航条上的版式按钮是同一组开关，哪边切的都会把另一边的勾选同步上
    auto* layoutMenu = viewMenu->addMenu(TR("页面布局"));
    layoutMenu->setObjectName(QStringLiteral("menuPageLayout"));
    auto* layoutGroup = new QActionGroup(this);
    layoutGroup->setExclusive(true);
    const struct {
        PdfViewWidget::LayoutMode mode;
        const char* name;
        const char* objectName;
        const char* tip;
    } kLayoutItems[] = {
        {PdfViewWidget::LayoutMode::Single, "单页", "layoutSingleAction",
         "一屏 1 页，竖着往下滚（连续滚动）"},
        {PdfViewWidget::LayoutMode::Duo, "双页", "layoutDuoAction", "一屏 2 页并排，跨页对照"},
        {PdfViewWidget::LayoutMode::Quad, "四页", "layoutQuadAction", "一屏 4 页，2×2 摆开"},
    };
    for (const auto& item : kLayoutItems) {
        QAction* act = layoutMenu->addAction(TR(item.name));
        act->setObjectName(QString::fromLatin1(item.objectName));
        act->setToolTip(TR(item.tip));
        act->setCheckable(true);
        act->setActionGroup(layoutGroup);
        act->setChecked(viewer_->layoutMode() == item.mode);
        const PdfViewWidget::LayoutMode mode = item.mode;
        connect(act, &QAction::triggered, this, [this, mode] { viewer_->setLayoutMode(mode); });
    }
    // 从导航条的版式按钮切过去时，菜单勾选跟着走
    connect(viewer_, &PdfViewWidget::layoutModeChanged, this, [this](int pagesPerScreen) {
        const char* objectNames[] = {"layoutSingleAction", "layoutDuoAction", "layoutQuadAction"};
        const int pageCounts[] = {1, 2, 4};
        for (int i = 0; i < 3; ++i) {
            auto* act = findChild<QAction*>(QString::fromLatin1(objectNames[i]));
            if (act != nullptr) act->setChecked(pageCounts[i] == pagesPerScreen);
        }
    });

    // 用户自己拖动面板（或拖成浮动窗口、点标题栏关闭）后，把菜单勾选状态跟真实状态对齐
    connect(fileDock_, &QDockWidget::dockLocationChanged, this, [this](Qt::DockWidgetArea area) {
        const bool right = (area == Qt::RightDockWidgetArea);
        if (dockRightAct_ != nullptr) dockRightAct_->setChecked(right);
        if (dockLeftAct_ != nullptr) dockLeftAct_->setChecked(!right);
    });
    connect(fileDock_, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        if (showFilesAct_ != nullptr) showFilesAct_->setChecked(visible);
        if (hideFilesAct_ != nullptr) hideFilesAct_->setChecked(!visible);
    });

    // ---- 帮助 ----
    auto* helpMenu = menuBar()->addMenu(TR("帮助(&H)"));
    helpMenu->addAction(TR("能力报告"), this, &MainWindow::showCapabilityReport);
    // Word/文档 -> PDF 依赖 LibreOffice；没装的话从这儿直接下官方安装包
    helpMenu->addAction(TR("LibreOffice 下载…"), this, &MainWindow::downloadLibreOffice);
    helpMenu->addSeparator();
    helpMenu->addAction(TR("检查更新…"), this, [this] { checkForUpdates(true); });
    // 关掉自动检查的开关（点过「永不再提示」后自动变未勾选，也能从这儿重新打开）
    autoUpdateAct_ = helpMenu->addAction(TR("启动时自动检查更新"));
    autoUpdateAct_->setCheckable(true);
    autoUpdateAct_->setChecked(!updateNeverCheck());
    connect(autoUpdateAct_, &QAction::toggled, this, [this](bool on) {
        setUpdateNeverCheck(!on);
        if (on) {
            // 重新打开时把"忽略此版本"和退避时间一起清掉，让下次启动就能查
            setUpdateSkippedToken(QString());
            clearNextUpdateCheck();
        }
    });
    helpMenu->addSeparator();
    helpMenu->addAction(TR("关于 简牍Pdf…"), this, &MainWindow::showAboutDialog);

    // ---- 语言：默认跟随系统，也可以手动钉成中文 / English（选择写进 JianxPdf.ini）----
    auto* langMenu = menuBar()->addMenu(TR("语言(&L)"));
    auto* langGroup = new QActionGroup(this);
    langGroup->setExclusive(true);
    struct LangChoice {
        const char* label;
        pw::i18n::Lang value;
    };
    // 语言名用各自的本名（英文界面里 "简体中文" 仍写中文），这样任何环境下都认得出该点哪个
    const LangChoice choices[] = {
        {"跟随系统", pw::i18n::Lang::Auto},
        {"简体中文", pw::i18n::Lang::Zh},
        {"English", pw::i18n::Lang::En},
    };
    const pw::i18n::Lang currentLang = pw::i18n::setting();
    for (const auto& choice : choices) {
        auto* act = langMenu->addAction(TR(choice.label));
        act->setCheckable(true);
        act->setChecked(currentLang == choice.value);
        langGroup->addAction(act);
        const pw::i18n::Lang value = choice.value;
        connect(act, &QAction::triggered, this, [this, value]() { switchLanguage(value); });
    }
}

void MainWindow::switchLanguage(pw::i18n::Lang lang) {
    if (pw::i18n::setting() == lang) return;
    // 内存与 ini 一起改：下次启动直接是用户选的语言
    pw::i18n::setSetting(lang);

    // 所有控件文案都是构造时按当时语言算好的，换语言最稳的做法是重开一个主窗口，
    // 把会话原样搬过去——不重启进程，文件列表、预览页、缩放都在。
    const Session session = captureSession();
    MainWindow* fresh = new MainWindow(converter_, jobs_);
    fresh->setAttribute(Qt::WA_DeleteOnClose);
    fresh->show();
    fresh->applySession(session);
    close();  // WA_DeleteOnClose：这个窗口随后被删掉
}

MainWindow::Session MainWindow::captureSession() const {
    Session s;
    if (fileList_ != nullptr) {
        for (int i = 0; i < fileList_->count(); ++i) {
            if (auto* it = fileList_->item(i)) s.files << it->data(Qt::UserRole).toString();
        }
        if (auto* cur = fileList_->currentItem()) s.selectedPath = cur->data(Qt::UserRole).toString();
    }
    if (viewer_ != nullptr) {
        s.previewPath = viewer_->currentPath();
        s.page = viewer_->currentPage();
        s.zoom = viewer_->zoom();
    }
    return s;
}

void MainWindow::applySession(const Session& session) {
    if (!session.files.isEmpty()) addPathsToFileList(session.files);
    if (fileList_ != nullptr && !session.selectedPath.isEmpty()) {
        for (int i = 0; i < fileList_->count(); ++i) {
            auto* it = fileList_->item(i);
            if (it != nullptr && it->data(Qt::UserRole).toString() == session.selectedPath) {
                fileList_->setCurrentItem(it);
                break;
            }
        }
    }
    if (!session.previewPath.isEmpty()) {
        previewPath(session.previewPath);
        if (session.zoom > 0.05 && viewer_ != nullptr) viewer_->setZoom(session.zoom);
        if (viewer_ != nullptr && session.page > 1) viewer_->showPage(session.page);
    }
}

void MainWindow::showAboutDialog() {
    // 版本号来自 CMake 的 project(VERSION)；改版本只动 CMakeLists，这里自动跟上
    const QString version = UpdateChecker::currentVersion();

    QMessageBox box(this);
    box.setWindowTitle(TR("关于 简牍Pdf"));
    box.setTextFormat(Qt::RichText);
    box.setIcon(QMessageBox::NoIcon);
    if (!windowIcon().isNull()) box.setIconPixmap(windowIcon().pixmap(72, 72));
    box.setText(TR("<h3>简牍Pdf</h3>")
                + TR("<p>PDF / Word 转换与预览编辑工具。界面是 Qt 6 Widgets，能力全部落在独立的 core 模块里")
                + TR("（C++17 + MuPDF 直接读写 PDF，docx / doc 转换走 LibreOffice 子进程），")
                + TR("所以同一套功能桌面界面、命令行、C ABI（web 壳）都能用。</p>")
                + TR("<p><b>功能一览</b></p>")
                + "<ul style=\"margin-top:0;\">"
                + TR("<li>转换：PDF ⇄ Word / 图片，批量队列、可取消、带进度</li>")
                + TR("<li>预览里直接改：拖框改字、加字、批注、超链接、表单、书签目录</li>")
                + TR("<li>页面：合并 / 拆分 / 抽取 / 重排 / 旋转 / 裁剪 / 插页</li>")
                + TR("<li>其他：文字与图片水印、压缩、加密解密、元数据、OCR 文字层</li>")
                + "</ul>"
                + TR("<p><b>版本：</b>%1<br/>")
                + TR("<b>联系人：</b>王先生<br/>")
                + TR("<b>邮箱：</b><a href=\"mailto:qazwsxwtc@163.com\">qazwsxwtc@163.com</a></p>")
                );
    box.setText(box.text().arg(version));
    // 让邮箱链接可点（默认 QMessageBox 里的富文本不响应链接）
    box.setTextInteractionFlags(Qt::TextBrowserInteraction);
    box.setStandardButtons(QMessageBox::Ok);
    if (auto* ok = box.button(QMessageBox::Ok)) ok->setText(TR("知道了"));
    box.exec();
}

void MainWindow::downloadLibreOffice() {
    if (loDownloader_ != nullptr && loDownloader_->running()) {
        QMessageBox::information(this, TR("LibreOffice 下载"),
                                 TR("已经有一个 LibreOffice 下载任务在进行。"));
        return;
    }

    auto* downloader = new LibreOfficeDownloader(this);
    loDownloader_ = downloader;

    const auto mb = [](qint64 bytes) {
        return QString::number(static_cast<double>(bytes) / (1024.0 * 1024.0), 'f', 1);
    };

    auto* progress = new QProgressDialog(TR("正在查询 LibreOffice 最新版本…"), TR("取消"),
                                         0, 0, this);
    progress->setObjectName(QStringLiteral("libreOfficeProgress"));
    progress->setWindowTitle(TR("下载 LibreOffice"));
    progress->setWindowModality(Qt::WindowModal);
    progress->setMinimumDuration(0);
    progress->setAutoClose(false);
    progress->setAutoReset(false);
    progress->setMinimumWidth(460);
    progress->show();

    connect(downloader, &LibreOfficeDownloader::status, progress,
            [progress](const QString& text) { progress->setLabelText(text); });
    connect(downloader, &LibreOfficeDownloader::progress, progress,
            [progress, mb](qint64 received, qint64 total) {
                if (total > 0) {
                    progress->setRange(0, 100);
                    progress->setValue(static_cast<int>(received * 100 / total));
                    progress->setLabelText(TR("正在下载 LibreOffice 安装包：%1 MB / %2 MB")
                                               .arg(mb(received), mb(total)));
                } else {
                    progress->setRange(0, 0);
                    progress->setLabelText(
                        TR("正在下载 LibreOffice 安装包：%1 MB").arg(mb(received)));
                }
            });
    connect(progress, &QProgressDialog::canceled, downloader, &LibreOfficeDownloader::cancel);

    connect(downloader, &LibreOfficeDownloader::finished, this,
            [this, downloader, progress](const QString& path, const QString& version) {
                progress->close();
                progress->deleteLater();
                if (loDownloader_ == downloader) loDownloader_ = nullptr;
                downloader->deleteLater();

                appendLog(TR("LibreOffice %1 安装包已下载：%2").arg(version, path));

                QMessageBox box(this);
                box.setIcon(QMessageBox::Question);
                box.setWindowTitle(TR("LibreOffice 下载完成"));
                box.setText(TR("LibreOffice %1 安装程序已下载完成。").arg(version));
                box.setInformativeText(
                    TR("文件：%1\n\n现在安装吗？安装完成后请重启 简牍Pdf，才能识别到 LibreOffice。")
                        .arg(path));
                auto* installBtn = box.addButton(TR("立即安装"), QMessageBox::AcceptRole);
                box.addButton(TR("稍后"), QMessageBox::RejectRole);
                box.setDefaultButton(installBtn);
                box.exec();
                if (box.clickedButton() != installBtn) {
                    appendLog(TR("安装包已保留：") + path);
                    return;
                }
                if (QDesktopServices::openUrl(QUrl::fromLocalFile(path))) {
                    appendLog(TR("已启动 LibreOffice 安装程序：") + path);
                } else {
                    QMessageBox::warning(
                        this, TR("无法启动安装程序"),
                        TR("没能启动安装程序，请手动打开：\n%1").arg(path));
                }
            });

    connect(downloader, &LibreOfficeDownloader::failed, this,
            [this, downloader, progress](const QString& reason) {
                progress->close();
                progress->deleteLater();
                if (loDownloader_ == downloader) loDownloader_ = nullptr;
                downloader->deleteLater();

                if (reason == TR("已取消下载")) {
                    appendLog(TR("已取消 LibreOffice 下载"));
                    return;
                }

                appendLog(TR("LibreOffice 下载失败：") + reason);
                QMessageBox box(this);
                box.setIcon(QMessageBox::Warning);
                box.setWindowTitle(TR("LibreOffice 下载失败"));
                box.setText(reason);
                box.setInformativeText(
                    TR("也可以手动打开 LibreOffice 官方下载页：\n%1")
                        .arg(QStringLiteral(
                            "https://www.libreoffice.org/download/download-libreoffice/")));
                auto* openBtn = box.addButton(TR("打开下载页"), QMessageBox::ActionRole);
                box.addButton(TR("关闭"), QMessageBox::RejectRole);
                box.exec();
                if (box.clickedButton() == openBtn) {
                    QDesktopServices::openUrl(QUrl(QStringLiteral(
                        "https://www.libreoffice.org/download/download-libreoffice/")));
                }
            });

    downloader->start();
}

void MainWindow::checkForUpdates(bool interactive) {
    if (updater_ == nullptr) return;
    // 「永不再提示」只拦自动检查：手动点「检查更新…」是用户主动要结果，照常查
    if (!interactive && updateNeverCheck()) return;
    // 这次查完就推后 18–30 小时（手动查也算），别下次启动又立刻打一遍接口
    postponeNextUpdateCheck(18LL * 3600 * 1000, 30LL * 3600 * 1000);
    updatePromptInteractive_ = interactive;
    if (interactive) appendLog(TR("正在检查更新…"));
    updater_->check(interactive);
}

void MainWindow::showUpdateAvailable(const UpdateChecker::Release& release) {
    // 自动检查时，这个版本被"忽略"过就不再打扰；手动检查始终给结果
    if (!updatePromptInteractive_ && updateSkippedToken() == updateReleaseToken(release)) return;

    QMessageBox box(this);
    box.setWindowTitle(TR("发现新版本"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::RichText);

    const QString current = UpdateChecker::currentVersion();
    const bool sameVersion = (release.version == current);

    QString text = sameVersion ? TR("<b>正式版 %1 已发布</b>").arg(release.version)
                               : TR("<b>发现新版本 %1</b>").arg(release.version);
    if (!sameVersion && release.prerelease) text += TR("（预发布版）");
    text += QStringLiteral("<br/>");
    text += sameVersion
                ? TR("当前 %1 是预发布版，正式版已发布，建议换成正式版。").arg(current)
                : TR("当前版本 %1，最新版本 %2，可以升级。").arg(current, release.version);
    if (!release.assetName.isEmpty()) {
        text += QStringLiteral("<br/>");
        text += TR("安装包：%1（%2 MB）")
                    .arg(release.assetName, QString::number(release.assetSize / 1024.0 / 1024.0, 'f', 0));
    }
    box.setText(text);
    box.setInformativeText(TR("下载地址：%1").arg(release.downloadUrl));

    auto* update = box.addButton(TR("立即更新"), QMessageBox::AcceptRole);
    auto* skip = box.addButton(TR("忽略此版本"), QMessageBox::ActionRole);
    auto* never = box.addButton(TR("永不再提示"), QMessageBox::DestructiveRole);
    box.setDefaultButton(update);
    box.exec();

    const QAbstractButton* clicked = box.clickedButton();
    if (clicked == update) {
        if (!release.downloadUrl.isEmpty() && !QDesktopServices::openUrl(QUrl(release.downloadUrl))) {
            QMessageBox::warning(this, TR("检查更新"),
                                 TR("打不开浏览器，请手动访问：%1").arg(release.downloadUrl));
        }
    } else if (clicked == skip) {
        setUpdateSkippedToken(updateReleaseToken(release));
        appendLog(TR("已忽略版本 %1 的更新提示").arg(release.version));
    } else if (clicked == never) {
        setUpdateNeverCheck(true);
        setUpdateSkippedToken(QString());
        if (autoUpdateAct_ != nullptr) autoUpdateAct_->setChecked(false);
        appendLog(TR("已关闭更新提示，可在「帮助 → 启动时自动检查更新」重新打开"));
    }
}

void MainWindow::dockFileList(bool rightSide) {
    if (fileDock_ == nullptr) return;
    addDockWidget(rightSide ? Qt::RightDockWidgetArea : Qt::LeftDockWidgetArea, fileDock_);
    fileDock_->show();
    fileDock_->raise();
}

void MainWindow::showFileList(bool visible) {
    if (fileDock_ == nullptr) return;
    fileDock_->setVisible(visible);
    if (visible) fileDock_->raise();
    if (showFilesAct_ != nullptr) showFilesAct_->setChecked(visible);
    if (hideFilesAct_ != nullptr) hideFilesAct_->setChecked(!visible);
}

void MainWindow::setLogVisible(bool visible) {
    if (logView_ == nullptr) return;
    // 隐藏前把当前高度记下来，下次显示（以及下次启动）沿用它
    if (!visible && logView_->isVisible() && logView_->height() > 40) {
        lastLogHeight_ = logView_->height();
    }
    logView_->setVisible(visible);
    // 勾选状态跟着走：hide 之后预览区由 splitter 自动铺满
    if (logShowAct_ != nullptr) logShowAct_->setChecked(visible);
    if (logHideAct_ != nullptr) logHideAct_->setChecked(!visible);
}

void MainWindow::saveViewState() {
    QSettings settings = viewSettings();
    settings.setValue(QStringLiteral("window/geometry"), saveGeometry());
    // QMainWindow::saveState() 一并记住 dock 的显隐、停靠侧、宽度和是否浮动
    settings.setValue(QStringLiteral("window/dockState"), saveState());
    settings.setValue(QStringLiteral("view/logVisible"), logView_ != nullptr && !logView_->isHidden());
    settings.setValue(QStringLiteral("view/logHeight"), lastLogHeight_);
    // QMainWindow::saveState() 不保存"被隐藏的 dock"，所以显隐单独存一份
    settings.setValue(QStringLiteral("view/fileListVisible"),
                      fileDock_ != nullptr && !fileDock_->isHidden());
    settings.setValue(QStringLiteral("view/bookmarkVisible"),
                      bookmarkDock_ != nullptr && !bookmarkDock_->isHidden());
    settings.setValue(QStringLiteral("view/navCollapsed"),
                      viewer_ != nullptr && viewer_->isNavCollapsed());
    // 页面版式（1/2/4 页一屏）：下次打开还按这个排
    settings.setValue(QStringLiteral("view/layoutMode"),
                      viewer_ != nullptr ? static_cast<int>(viewer_->layoutMode()) : 1);
    settings.sync();
}

void MainWindow::restoreViewState() {
    QSettings settings = viewSettings();

    // 几何：有记录就用记录的（没记录时用构造里 centerOnScreen() 的居中位置）
    const QByteArray geometry = settings.value(QStringLiteral("window/geometry")).toByteArray();
    if (!geometry.isEmpty()) restoreGeometry(geometry);
    const QByteArray dockState = settings.value(QStringLiteral("window/dockState")).toByteArray();
    if (!dockState.isEmpty()) restoreState(dockState);

    lastLogHeight_ = qMax(60, settings.value(QStringLiteral("view/logHeight"), 140).toInt());
    if (splitter_ != nullptr) splitter_->setSizes({640, lastLogHeight_});
    setLogVisible(settings.value(QStringLiteral("view/logVisible"), true).toBool());
    // 底部导航条上次是收起状态的话，这次也别自己弹开
    if (viewer_ != nullptr) {
        viewer_->setNavCollapsed(settings.value(QStringLiteral("view/navCollapsed"), false).toBool());
        // 上次的页面版式（没记过 = 单页）：setLayoutMode 会把菜单勾选一起同步
        const int layoutMode = settings.value(QStringLiteral("view/layoutMode"), 1).toInt();
        viewer_->setLayoutMode(layoutMode == 4   ? PdfViewWidget::LayoutMode::Quad
                               : layoutMode == 2 ? PdfViewWidget::LayoutMode::Duo
                                                 : PdfViewWidget::LayoutMode::Single);
    }

    // restoreState 之后 dock 的真实状态可能和菜单的初始勾选不同：统一按真实状态同步一遍
    if (fileDock_ != nullptr) {
        // 注意 restoreState 会把隐藏的 dock 重新显示出来，所以显隐要用自己存的键再压一次
        showFileList(settings.value(QStringLiteral("view/fileListVisible"), true).toBool());
        const bool right = dockWidgetArea(fileDock_) == Qt::RightDockWidgetArea;
        if (dockRightAct_ != nullptr) dockRightAct_->setChecked(right);
        if (dockLeftAct_ != nullptr) dockLeftAct_->setChecked(!right);
    }
    // 书签面板：restoreState 会把隐藏的 dock 重新显示出来，所以这里用自己的键再压一次
    setBookmarksVisible(settings.value(QStringLiteral("view/bookmarkVisible"), true).toBool());
}

void MainWindow::closeEvent(QCloseEvent* event) {
    // 有没保存的批注先问一句：保存 / 不保存 / 取消
    if (!maybeSaveAnnotations()) {
        event->ignore();
        return;
    }
    // 只记视图状态（面板显隐/停靠侧/日志高度/窗口几何），任务数据不落盘
    saveViewState();
    QMainWindow::closeEvent(event);
}

void MainWindow::centerOnScreen() {
    QScreen* screen = QGuiApplication::primaryScreen();
    if (screen == nullptr) return;
    const QRect avail = screen->availableGeometry();

    // 先按可用区域收缩尺寸：1366×768 / 1536×864 这些本机分辨率下，
    // 1280×860 会高过任务栏上方的可用区，硬居中会把底边切掉。
    const QSize preferred(1280, 860);
    const int w = qMin(preferred.width(), qMax(960, avail.width() - 64));
    const int h = qMin(preferred.height(), qMax(600, avail.height() - 64));
    resize(w, h);

    const int x = avail.x() + (avail.width() - w) / 2;
    const int y = avail.y() + (avail.height() - h) / 2;
    move(qMax(avail.x(), x), qMax(avail.y(), y));
}

void MainWindow::addFiles() {
    const QStringList files = QFileDialog::getOpenFileNames(
        this, TR("选择文件"), QString(),
        TR("文档 (*.pdf *.docx *.doc *.odt *.rtf *.txt *.xlsx *.pptx);;所有文件 (*.*)"));
    addPathsToFileList(files);
}

QStringList MainWindow::supportedExtensions() {
    // 与"添加文件…"的过滤器保持一致；拖拽时按这个表挑文件，别的一律忽略
    return {QStringLiteral("pdf"), QStringLiteral("docx"), QStringLiteral("doc"),
            QStringLiteral("odt"), QStringLiteral("rtf"), QStringLiteral("txt"),
            QStringLiteral("xlsx"), QStringLiteral("pptx")};
}

int MainWindow::addPathsToFileList(const QStringList& paths) {
    if (paths.isEmpty() || fileList_ == nullptr) return 0;

    const QStringList exts = supportedExtensions();
    int added = 0;
    int rejected = 0;
    for (const QString& raw : paths) {
        if (raw.trimmed().isEmpty()) continue;
        const QString absolute = QFileInfo(raw).absoluteFilePath();
        const QString ext = fileExt(absolute);
        if (!exts.contains(ext)) {
            ++rejected;
            continue;
        }
        // 同一个文件重复拖进来没有意义，跳过
        bool exists = false;
        for (int i = 0; i < fileList_->count(); ++i) {
            if (fileList_->item(i)->data(Qt::UserRole).toString() == absolute) {
                exists = true;
                break;
            }
        }
        if (exists) continue;

        auto* item = new QListWidgetItem(QFileInfo(absolute).fileName(), fileList_);
        item->setData(Qt::UserRole, absolute);
        item->setToolTip(absolute);
        ++added;
    }

    if (added > 0) {
        appendLog(TR("已添加 %1 个文件").arg(added));
    }
    if (rejected > 0) {
        appendLog(TR("忽略 %1 个不支持的文件（只收 pdf/docx/doc/odt/rtf/txt/xlsx/pptx）")
                      .arg(rejected));
    }
    return added;
}

// 命令行进来的文件（打开方式 / 双击 PDF / 拖到 exe 上）：
// 入列后挑第一个 PDF 预览，其余留在列表里等用户自己点。
void MainWindow::openFilesFromCommandLine(const QStringList& paths) {
    if (paths.isEmpty() || fileList_ == nullptr) return;

    // 先入列（内部已做扩展名过滤与去重），再把列表里第一个 PDF 预览出来
    addPathsToFileList(paths);

    const QString firstPdf = [this]() -> QString {
        for (int i = 0; i < fileList_->count(); ++i) {
            const QString p = fileList_->item(i)->data(Qt::UserRole).toString();
            if (fileExt(p) == QStringLiteral("pdf") && QFileInfo::exists(p)) return p;
        }
        return QString();
    }();
    if (firstPdf.isEmpty()) return;

    for (int i = 0; i < fileList_->count(); ++i) {
        if (fileList_->item(i)->data(Qt::UserRole).toString() == firstPdf) {
            fileList_->setCurrentRow(i);
            break;
        }
    }
    previewPath(firstPdf);
}

void MainWindow::previewPath(const QString& path) {
    if (fileExt(path) != QStringLiteral("pdf")) return;
    // 换文档前先处理未保存的批注；取消就停在当前文档
    if (!annotDraftPath_.isEmpty() && path != annotDraftPath_) {
        if (!maybeSaveAnnotations()) return;
    }
    QString error;
    if (!viewer_->openDocument(path, &error)) {
        appendLog(TR("预览失败: ") + error);
        refreshBookmarkTree(QString());
        return;
    }
    // 切换文档时把书签面板换成新文档的目录树
    refreshBookmarkTree(path);
}

// ---- 窗口级拖放：拖到预览区、日志区、空白处都能入列 ----

void MainWindow::dragEnterEvent(QDragEnterEvent* e) {
    if (e->mimeData() != nullptr && e->mimeData()->hasUrls()) {
        e->acceptProposedAction();
        return;
    }
    QMainWindow::dragEnterEvent(e);
}

void MainWindow::dragMoveEvent(QDragMoveEvent* e) {
    if (e->mimeData() != nullptr && e->mimeData()->hasUrls()) {
        e->acceptProposedAction();
        return;
    }
    QMainWindow::dragMoveEvent(e);
}

void MainWindow::dropEvent(QDropEvent* e) {
    if (e->mimeData() == nullptr || !e->mimeData()->hasUrls()) {
        QMainWindow::dropEvent(e);
        return;
    }
    QStringList paths;
    for (const QUrl& url : e->mimeData()->urls()) {
        if (!url.isLocalFile()) continue;
        paths << QFileInfo(url.toLocalFile()).absoluteFilePath();
    }
    e->acceptProposedAction();
    e->setDropAction(Qt::CopyAction);

    if (paths.empty()) {
        appendLog(TR("拖入的内容不是本地文件，已忽略"));
        return;
    }
    if (addPathsToFileList(paths) > 0 && paths.size() == 1) previewPath(paths.first());
}

void MainWindow::removeSelected() {
    for (auto* item : fileList_->selectedItems()) delete item;
}

void MainWindow::clearFiles() {
    fileList_->clear();
    // 列表清空后预览也会被关，书签面板跟着空掉，避免留着上一份文档的树被误写
    refreshBookmarkTree(QString());
}

void MainWindow::showFileListMenu(const QPoint& pos) {
    // 右键点在未选中的行上时，先把它选中，避免"右键 A 却删掉了之前选的 B"
    auto* item = fileList_->itemAt(pos);
    if (item != nullptr && !item->isSelected()) {
        fileList_->clearSelection();
        item->setSelected(true);
        fileList_->setCurrentItem(item);
    }

    QMenu menu(this);
    auto* previewAct = menu.addAction(TR("预览"));
    previewAct->setEnabled(item != nullptr &&
                           fileExt(item->data(Qt::UserRole).toString()) == QStringLiteral("pdf"));
    menu.addSeparator();
    auto* removeAct = menu.addAction(TR("删除"));
    removeAct->setToolTip(TR("从列表移除选中的文件，磁盘上的文件不动"));
    auto* clearAct = menu.addAction(TR("清空"));
    clearAct->setToolTip(TR("清空整个待处理列表，磁盘上的文件不动"));
    auto* renameAct = menu.addAction(TR("重命名文件…"));
    renameAct->setToolTip(TR("改磁盘上的真实文件名（选中单个文件时可用）"));

    const bool hasItems = fileList_->count() > 0;
    removeAct->setEnabled(hasItems);
    clearAct->setEnabled(hasItems);
    renameAct->setEnabled(fileList_->selectedItems().size() == 1);

    QAction* chosen = menu.exec(fileList_->viewport()->mapToGlobal(pos));
    if (chosen == nullptr) return;
    if (chosen == previewAct) {
        previewSelected();
    } else if (chosen == removeAct) {
        const int n = fileList_->selectedItems().size();
        removeSelected();
        appendLog(TR("已从列表删除 %1 个文件（磁盘上的文件未改动）").arg(n));
    } else if (chosen == clearAct) {
        const int n = fileList_->count();
        clearFiles();
        appendLog(TR("已清空待处理列表（%1 个文件，磁盘上的文件未改动）").arg(n));
    } else if (chosen == renameAct) {
        renameSelectedFile();
    }
}

void MainWindow::renameSelectedFile() {
    auto* item = fileList_->currentItem();
    if (item == nullptr || fileList_->selectedItems().size() != 1) {
        QMessageBox::information(this, TR("重命名"),
                                 TR("先在列表里选中一个文件再重命名"));
        return;
    }

    const QString oldPath = item->data(Qt::UserRole).toString();
    const QFileInfo info(oldPath);
    bool ok = false;
    const QString newName = QInputDialog::getText(
                                this, TR("重命名文件"),
                                TR("新文件名（含扩展名）：\n当前：%1").arg(oldPath),
                                QLineEdit::Normal, info.fileName(), &ok)
                                .trimmed();
    if (!ok || newName.isEmpty() || newName == info.fileName()) return;

    // Windows 文件名非法字符先本地拦下，别等 rename 抛一个看不懂的系统错误
    static const QString kIllegal = QStringLiteral("\\/:*?\"<>|");
    for (const QChar c : newName) {
        if (kIllegal.contains(c)) {
            QMessageBox::warning(this, TR("文件名不合法"),
                                 TR("文件名里不能有 \\ / : * ? \" < > | 这些字符"));
            return;
        }
    }
    if (newName.endsWith(QLatin1Char(' ')) || newName.endsWith(QLatin1Char('.'))) {
        QMessageBox::warning(this, TR("文件名不合法"),
                             TR("文件名结尾不能是空格或句点"));
        return;
    }

    const QString newPath = info.absolutePath() + QLatin1Char('/') + newName;
    if (QFileInfo::exists(newPath)) {
        QMessageBox::warning(this, TR("重命名失败"),
                             TR("目标文件已存在：\n%1").arg(newPath));
        return;
    }

    std::error_code ec;
    std::filesystem::rename(pw::fsPath(oldPath.toUtf8().toStdString()),
                            pw::fsPath(newPath.toUtf8().toStdString()), ec);
    if (ec) {
        QMessageBox::warning(this, TR("重命名失败"),
                             TR("系统返回：%1\n（文件可能正被其他程序占用）")
                                 .arg(QString::fromStdString(ec.message())));
        return;
    }

    item->setText(newName);
    item->setData(Qt::UserRole, newPath);
    item->setToolTip(newPath);
    // 正在预览的就是这个文件时，跟着重开预览，免得预览还指向已经不存在的旧路径
    if (viewer_ != nullptr && viewer_->currentPath() == oldPath) previewPath(newPath);
    appendLog(TR("已重命名: %1 -> %2").arg(info.fileName(), newName));
}

QStringList MainWindow::allFiles() const {
    QStringList out;
    for (int i = 0; i < fileList_->count(); ++i) out << fileList_->item(i)->data(Qt::UserRole).toString();
    return out;
}

void MainWindow::previewSelected() {
    auto* item = fileList_->currentItem();
    if (item == nullptr) return;
    const QString path = item->data(Qt::UserRole).toString();
    if (fileExt(path) != QStringLiteral("pdf")) {
        appendLog(TR("只有 PDF 可以预览，其他格式请先转成 PDF"));
        return;
    }
    // 统一走 previewPath：双击列表换文档时书签面板也要跟着换成新文档的目录
    previewPath(path);
}

void MainWindow::startConversion() {
    QStringList files = selectedFiles();
    if (files.isEmpty()) {
        // 列表空时不再只写日志：弹提示，让用户先把文件加到主界面的文件列表里
        if (!promptAddFilesFirst()) return;
        files = selectedFiles();
        if (files.isEmpty()) return;
    }

    // 选好文件后弹目标格式（不直接在主界面猜"用户想要什么格式"）。
    // 提交任务和转换进度都归这个窗口自己管：它把文件交给共享的 JobQueue，
    // 并在窗口里显示进度；主窗口的日志仍会照常收到每个任务的进度行。
    ConvertDialog dlg(files, jobs_, this);
    dlg.exec();
}

void MainWindow::applyJob(const pw::JobInfo& info) {
    appendLog(QStringLiteral("[#%1] %2%% %3 — %4")
                  .arg(info.id)
                  .arg(info.progress)
                  .arg(QString::fromStdString(info.message))
                  .arg(QString::fromStdString(info.source.filename().string())));
    refreshJobProgress();
}

void MainWindow::refreshJobProgress() {
    if (progressHost_ == nullptr || jobs_ == nullptr) return;

    const std::vector<pw::JobInfo> snapshot = jobs_->snapshot();
    int active = 0;
    int firstActiveId = 0;
    QStringList runningNames;
    for (const auto& job : snapshot) {
        if (job.state != pw::JobState::Pending && job.state != pw::JobState::Running) continue;
        ++active;
        if (firstActiveId == 0 || job.id < firstActiveId) firstActiveId = job.id;
        if (job.state == pw::JobState::Running) {
            runningNames << QString::fromStdString(job.source.filename().string());
        }
    }

    if (active == 0) {
        finishJobProgress();
        return;
    }

    // 队列里留着以前跑完的任务，只有 id >= 本轮起点 的才算进这条进度里
    if (batchFirstJobId_ == 0) batchFirstJobId_ = firstActiveId;

    int total = 0;
    int settled = 0;
    int sum = 0;
    for (const auto& job : snapshot) {
        if (job.id < batchFirstJobId_) continue;
        ++total;
        const bool finished = job.state == pw::JobState::Done ||
                              job.state == pw::JobState::Failed ||
                              job.state == pw::JobState::Cancelled;
        if (finished) ++settled;
        sum += finished ? 100 : job.progress;   // 失败/取消也算"这个文件处理完了"
    }

    const int percent = total > 0 ? sum / total : 0;
    progress_->setValue(percent);
    progressText_->setText(TR("转换中 %1%").arg(percent));
    // 数量放 tooltip：状态栏只有一条 6px 的细条，挤"2/5"反而看不出走到哪了
    QString tip = TR("共 %1 个文件，已完成 %2 个").arg(total).arg(settled);
    if (!runningNames.isEmpty()) {
        tip += QLatin1Char('\n')
               + TR("正在处理：%1").arg(runningNames.join(QStringLiteral("、")));
    }
    progressHost_->setToolTip(tip);
    progressHost_->show();
}

void MainWindow::finishJobProgress() {
    if (progressHost_ == nullptr) return;
    // 用 isHidden 而不是 isVisible：窗口本身没显示时（冒烟截图前）也要能正确判断
    if (progressHost_->isHidden() || batchFirstJobId_ == 0) {
        // 本来就没显示（或不是本轮起来的），直接保持收起
        batchFirstJobId_ = 0;
        progressHost_->hide();
        return;
    }

    // 收之前先看一眼本轮结果：失败的任务也要如实说，别一律报"完成"
    int done = 0;
    int failed = 0;
    if (jobs_ != nullptr) {
        for (const auto& job : jobs_->snapshot()) {
            if (job.id < batchFirstJobId_) continue;
            if (job.state == pw::JobState::Done) ++done;
            else if (job.state == pw::JobState::Failed) ++failed;
        }
    }
    const int rounded = failed > 0 ? (done * 100 / qMax(1, done + failed)) : 100;
    progress_->setValue(rounded);
    progressText_->setText(failed > 0 ? TR("结束：%1 个成功、%2 个失败").arg(done).arg(failed)
                                      : TR("转换完成"));
    batchFirstJobId_ = 0;

    // 停 1.2 秒让人看见"到 100%"，再收起；期间如果又开了新任务就不收（新任务自己会显示）
    QTimer::singleShot(1200, this, [this] {
        if (progressHost_ == nullptr || jobs_ == nullptr) return;
        for (const auto& job : jobs_->snapshot()) {
            if (job.state == pw::JobState::Pending || job.state == pw::JobState::Running) return;
        }
        progressHost_->hide();
        progress_->setValue(0);
        progressText_->clear();
        progressHost_->setToolTip(QString());
    });
}

QStringList MainWindow::selectedFiles() const {
    QStringList out;
    for (auto* item : fileList_->selectedItems()) out << item->data(Qt::UserRole).toString();
    if (out.isEmpty()) out = allFiles();
    return out;
}

QStringList MainWindow::selectedPdfs() const {
    QStringList out;
    const QStringList candidates = selectedFiles();
    for (const auto& path : candidates) {
        if (fileExt(path) == QStringLiteral("pdf")) out << path;
    }
    return out;
}

void MainWindow::mergePdfs() {
    // 合并对话框自己负责选文件、跑合并、显示进度和结果
    MergeDialog dlg(selectedPdfs(), converter_->pdfBackend(), this);
    connect(&dlg, &MergeDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::splitPdf() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;

    // 页数、输出目录、进度都在这个窗口里；主界面只收日志
    SplitDialog dlg(converter_->pdfBackend(), source, this);
    connect(&dlg, &SplitDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::extractPages() {
    // 源文件、页码范围、执行与进度都在对话框里；这里只负责把结果写进主界面日志
    const QString current = viewer_ != nullptr ? viewer_->currentPath() : QString();
    const QStringList selectedPdfList = selectedPdfs();
    QStringList candidates;
    for (const auto& path : (selectedPdfList.isEmpty() ? allFiles() : selectedPdfList)) {
        if (fileExt(path) == QStringLiteral("pdf")) candidates << path;
    }
    ExtractDialog dlg(converter_->pdfBackend(), candidates, current, this);
    connect(&dlg, &ExtractDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

bool MainWindow::promptAddFilesFirst() {
    // 列表被隐藏时先把面板露出来：提示里让用户"在主界面的文件列表里添加文件"，
    // 面板藏着他会找不到地方加。
    if (fileDock_ != nullptr && !fileDock_->isVisible()) showFileList(true);

    const bool listEmpty = (fileList_ == nullptr || fileList_->count() == 0);

    QMessageBox box(this);
    box.setIcon(QMessageBox::Information);
    box.setWindowTitle(TR("请先添加文件"));
    if (listEmpty) {
        box.setText(TR("文件列表里还没有文件，这个操作现在做不了。"));
        box.setInformativeText(TR("请先在主界面的「待处理文件」列表里添加文件：点下面的「添加文件…」、"
                                  "按 Ctrl+O，或者直接把文件拖进窗口；加好文件之后再执行这个操作。"));
    } else {
        box.setText(TR("文件列表里还没有 PDF，这个操作现在做不了。"));
        box.setInformativeText(TR("这个功能要拿 PDF 当源文件：请先添加 PDF，"
                                  "或者先把列表里的其他格式转换成 PDF 再操作。"));
    }
    auto* addBtn = box.addButton(TR("添加文件…"), QMessageBox::AcceptRole);
    box.addButton(TR("知道了"), QMessageBox::RejectRole);
    box.setDefaultButton(addBtn);
    box.exec();
    if (box.clickedButton() != addBtn) return false;

    // addFiles() 是同步的（QFileDialog 模态阻塞），返回时列表里已经有新文件了
    addFiles();
    return fileList_ != nullptr && fileList_->count() > 0;
}

QString MainWindow::choosePdfSource() {
    const QString previewed = viewer_ != nullptr ? viewer_->currentPath() : QString();
    if (!previewed.isEmpty()) return previewed;

    QStringList pdfs = selectedPdfs();
    if (pdfs.size() == 1) return pdfs.first();

    // 一个 PDF 都没有：以前这里只往日志里写一行，日志面板一隐藏就等于"点了没反应"，
    // 所以改成明确弹提示，让用户先到主界面的文件列表里加文件。
    if (pdfs.isEmpty()) {
        if (!promptAddFilesFirst()) return QString();
        // 用户刚从「添加文件…」回来：重新取一次源，能用就直接继续（不用再点一遍菜单）
        pdfs = selectedPdfs();
        if (pdfs.size() == 1) return pdfs.first();
        if (pdfs.isEmpty()) {
            appendLog(TR("列表里还没有 PDF：先添加 PDF，或先把其他格式转换成 PDF"));
            return QString();
        }
    }

    bool ok = false;
    const QString chosen = QInputDialog::getItem(this, TR("选择 PDF"),
                                                 TR("对哪一个 PDF 执行："), pdfs, 0, false, &ok);
    return ok ? chosen : QString();
}

void MainWindow::editPages() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    auto document = (source == viewer_->currentPath()) ? viewer_->document() : nullptr;
    PageEditorDialog dlg(converter_->pdfBackend(), source, document, QString(), this);
    connect(&dlg, &PageEditorDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    if (dlg.exec() == QDialog::Accepted) {
        statusBar()->showMessage(TR("页面编辑完成，见日志"), 5000);
    }
}

// ---- 文档级工具的五个独立入口 ----
// 共同点：先确定"对哪个 PDF 干活"（当前预览 > 唯一选中 > 让用户选），
// 再开一个只负责一件事的窗口；窗口里的操作结果通过 logMessage 回流到主界面日志。

void MainWindow::openMetadata() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    MetadataDialog dlg(converter_->pdfBackend(), source, this);
    connect(&dlg, &MetadataDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::openSecurity() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    SecurityDialog dlg(converter_->pdfBackend(), source, this);
    connect(&dlg, &SecurityDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::openSignature() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    // 签名需要 .pfx/.p12 证书；构建时没编进 OpenSSL 就在窗口里说清楚原因，入口不消失
    SignatureDialog dlg(converter_->pdfBackend(), source, this);
    connect(&dlg, &SignatureDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::openCompress() {    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    CompressDialog dlg(converter_->pdfBackend(), source, this);
    connect(&dlg, &CompressDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::openWatermark() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    WatermarkDialog dlg(converter_->pdfBackend(), source, this);
    connect(&dlg, &WatermarkDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::openRedact() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    RedactDialog dlg(converter_->pdfBackend(), source, this);
    connect(&dlg, &RedactDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::openImageToPdf() {
    // 图片转 PDF 不需要源 PDF：默认输出目录取当前预览文件所在目录，否则用列表第一个文件
    QString dir;
    if (viewer_ != nullptr && !viewer_->currentPath().isEmpty()) {
        dir = QFileInfo(viewer_->currentPath()).absolutePath();
    } else if (!allFiles().isEmpty()) {
        dir = QFileInfo(allFiles().first()).absolutePath();
    }
    ImageToPdfDialog dlg(converter_->pdfBackend(), dir, this);
    connect(&dlg, &ImageToPdfDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::openOcr() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    OcrDialog dlg(converter_->pdfBackend(), source, this);
    connect(&dlg, &OcrDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

// ---- 打印 --------------------------------------------------------------------
//
// 和别的工具一样先定源：正在预览的就是它；没有预览就按「唯一选中 > 让用户选」。
// 预览里的文档句柄直接复用（不用再解析一遍），没预览过的文件才临时 open 一次。

void MainWindow::printPdf() { openPrintDialog(0); }

void MainWindow::openPrintDialog(int onlyPage) {
    QString source = viewer_ != nullptr ? viewer_->currentPath() : QString();
    std::shared_ptr<pw::IPdfDocument> document;

    if (source.isEmpty()) {
        source = choosePdfSource();
        if (source.isEmpty()) return;
    }
    if (viewer_ != nullptr && source == viewer_->currentPath()) document = viewer_->document();

    if (!document) {
        auto backend = converter_->pdfBackend();
        if (backend == nullptr) {
            QMessageBox::warning(this, TR("打印"), TR("PDF 后端不可用，无法打开这个文件。"));
            return;
        }
        if (!backend->available()) {
            QMessageBox::warning(this, TR("打印"),
                                 TR("PDF 后端不可用，无法打开这个文件：%1")
                                     .arg(QString::fromStdString(backend->unavailableReason())));
            return;
        }
        auto opened = backend->open(pw::fsPath(source.toUtf8().toStdString()));
        if (!opened.ok()) {
            QMessageBox::warning(this, TR("打印"), TR("打不开这个 PDF：%1")
                                                     .arg(QString::fromStdString(
                                                         opened.status().toString())));
            return;
        }
        document = opened.value();
    }

    const int currentPage = (viewer_ != nullptr && !viewer_->currentPath().isEmpty())
                                ? viewer_->currentPage()
                                : 1;
    PrintDialog dlg(document, source, currentPage, onlyPage, this);
    connect(&dlg, &PrintDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

void MainWindow::openBatch(int op) {
    const auto batchOp = static_cast<BatchOp>(op);

    // 批量转换收 PDF 和 Office 文档：预填时按可转换扩展名过滤，别把图片之类塞进去
    if (batchOp == BatchOp::Convert) {
        const QStringList exts = convertibleExtensions();
        QStringList candidates;
        for (const auto& path : selectedFiles()) {
            if (exts.contains(fileExt(path))) candidates << path;
        }
        BatchDialog dlg(converter_->pdfBackend(), converter_, batchOp, candidates, this);
        connect(&dlg, &BatchDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
        dlg.exec();
        return;
    }

    // 预填列表：选中的 PDF 优先，没选就取列表里全部 PDF；一个都没有也照开窗口，
    // 用户可以在批量窗口里添加或拖入文件。
    QStringList candidates = selectedPdfs();
    if (candidates.isEmpty()) {
        for (const auto& path : allFiles()) {
            if (fileExt(path) == QStringLiteral("pdf")) candidates << path;
        }
    }
    BatchDialog dlg(converter_->pdfBackend(), static_cast<BatchOp>(op), candidates, this);
    connect(&dlg, &BatchDialog::logMessage, this, [this](const QString& text) { appendLog(text); });
    dlg.exec();
}

// ---- 编辑与批注：5 个窗口（外加 PDF 工具菜单里的「手写签名」）--------------------
//
// 这些窗口一律**非模态**（show() 而不是 exec()）。它们是"一边看预览一边填"的工具：
// 模态会把主窗口和预览一起框死——用户点「在预览里框选」时，鼠标事件根本到不了预览，
// 这才是"框选点不动、窗口挡住预览"的根子。同一时间只留一个，开新窗口先收旧的。
namespace {
void presentEditDialog(QPointer<QDialog>& slot, QDialog* dlg) {
    if (slot != nullptr) {
        slot->close();
        slot->deleteLater();
    }
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    slot = dlg;
    dlg->show();
    dlg->raise();
    dlg->activateWindow();
}
} // namespace

void MainWindow::openTextImage() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;

    // 「修改文字、图片」下面其实两条路：批量改文字走查找替换，换图走替换图片窗口
    QMessageBox box(this);
    box.setWindowTitle(TR("修改文字、图片"));
    box.setText(TR("要改哪一类内容？"));
    auto* textBtn = box.addButton(TR("增删改文字"), QMessageBox::ActionRole);
    auto* imageBtn = box.addButton(TR("替换图片"), QMessageBox::ActionRole);
    box.addButton(TR("取消"), QMessageBox::RejectRole);
    box.exec();
    if (box.clickedButton() == textBtn) {
        auto* dlg = new FindReplaceDialog(converter_->pdfBackend(), source, this);
        connect(dlg, &FindReplaceDialog::logMessage, this, &MainWindow::appendLog);
        presentEditDialog(editDialog_, dlg);
    } else if (box.clickedButton() == imageBtn) {
        auto* dlg = new ReplaceImageDialog(converter_->pdfBackend(), source, viewer_, this);
        connect(dlg, &ReplaceImageDialog::logMessage, this, &MainWindow::appendLog);
        connect(dlg, &QDialog::finished, this, [this]() {
            if (viewer_ != nullptr) viewer_->setSelectMode(false);
        });
        presentEditDialog(editDialog_, dlg);
    }
}

void MainWindow::openAnnot() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    // 预览里可能挂着一份批注草稿：继续往草稿上加，保存目标仍是原文件
    QString target = source;
    if (!annotDraftPath_.isEmpty() && source == annotDraftPath_) {
        target = annotBasePath_;
    }
    auto* dlg = new AnnotDialog(converter_->pdfBackend(), source, viewer_, this);
    dlg->setSaveTarget(target);
    connect(dlg, &AnnotDialog::logMessage, this, &MainWindow::appendLog);
    connect(dlg, &AnnotDialog::annotAdded, this, &MainWindow::onAnnotAdded);
    connect(dlg, &QDialog::finished, this, [this]() {
        if (viewer_ != nullptr) viewer_->setSelectMode(false);
    });
    presentEditDialog(editDialog_, dlg);
}

void MainWindow::openAnnotManager() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    auto* dlg = new AnnotManagerDialog(converter_->pdfBackend(), source, viewer_, this);
    connect(dlg, &AnnotManagerDialog::logMessage, this, &MainWindow::appendLog);
    presentEditDialog(editDialog_, dlg);
}

void MainWindow::openLink() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    auto* dlg = new LinkDialog(converter_->pdfBackend(), source, viewer_, this);
    connect(dlg, &LinkDialog::logMessage, this, &MainWindow::appendLog);
    connect(dlg, &QDialog::finished, this, [this]() {
        if (viewer_ != nullptr) viewer_->setSelectMode(false);
    });
    presentEditDialog(editDialog_, dlg);
}

void MainWindow::openSignImage() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    auto* dlg = new SignImageDialog(converter_->pdfBackend(), source, viewer_, this);
    connect(dlg, &SignImageDialog::logMessage, this, &MainWindow::appendLog);
    connect(dlg, &QDialog::finished, this, [this]() {
        if (viewer_ != nullptr) viewer_->setSelectMode(false);
    });
    presentEditDialog(editDialog_, dlg);
}

void MainWindow::openFindReplace() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    auto* dlg = new FindReplaceDialog(converter_->pdfBackend(), source, this);
    connect(dlg, &FindReplaceDialog::logMessage, this, &MainWindow::appendLog);
    presentEditDialog(editDialog_, dlg);
}

void MainWindow::openForm() {
    const QString source = choosePdfSource();
    if (source.isEmpty()) return;
    auto* dlg = new FormDialog(converter_->pdfBackend(), source, viewer_, this);
    connect(dlg, &FormDialog::logMessage, this, &MainWindow::appendLog);
    connect(dlg, &QDialog::finished, this, [this]() {
        if (viewer_ != nullptr) viewer_->setSelectMode(false);
    });
    presentEditDialog(editDialog_, dlg);
}

void MainWindow::showCapabilityReport() {
    QMessageBox::information(this, TR("能力报告"),
                             QString::fromStdString(converter_->capabilityReport()));
}

void MainWindow::appendLog(const QString& text) {
    logView_->appendPlainText(text);
}
