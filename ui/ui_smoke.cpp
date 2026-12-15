// 界面冒烟测试：不需要真实屏幕，验证
//   1) 主窗口的菜单/停靠面板/工具栏能被真实构造
//   2) 各对话框（转换 / 合并 / 抽取 / 页面编辑 / 元数据 / 加解密 / 压缩 / 水印 / 图片转 PDF）
//      能被构造且校验逻辑正常
//   3) 任务队列带密码的转换真能跑完（可选，传密码参数才跑）
//   4) 把主窗口和各对话框 grab() 成 PNG，供人眼核查布局
// 只在 JIANXPDF_BUILD_UI_SMOKE=ON 时编进来。
#include <QTableWidget>
#include "I18nUi.h"
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QColor>
#include <QColorDialog>
#include <QFile>
#include <QRectF>
#include <QGuiApplication>
#include <QImage>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QRubberBand>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPrintPreviewWidget>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QFile>
#include <QMessageBox>
#include <QTabWidget>
#include <QTextDocumentFragment>
#include <QTreeWidget>
#include <QTimer>
#include <QElapsedTimer>
#include <QThread>
#include <QToolBar>
#include <QToolButton>
#include <QUrl>
#include <QWheelEvent>
#include <cstdio>
#include <QDir>
#include <algorithm>
#include <filesystem>
#include <functional>
#include <functional>
#include <memory>
#include <mutex>
#include <set>

#include "CompressDialog.h"
#include "ConvertDialog.h"
#include "BatchDialog.h"
#include "DropListWidget.h"
#include "ExtractDialog.h"
#include "DialogCommon.h"
#include "SplitDialog.h"
#include "ImageToPdfDialog.h"
#include "EditDialogs.h"
#include "OcrDialog.h"
#include "MainWindow.h"
#include "LibreOfficeDownloader.h"
#include "MergeDialog.h"
#include "MetadataDialog.h"
#include "PageEditorDialog.h"
#include "PdfViewWidget.h"
#include "PrintDialog.h"
#include "SecurityDialog.h"
#include "SignatureDialog.h"
#include "SignImageDialog.h"
#include "SignaturePad.h"
#include "WatermarkDialog.h"
#include "RedactDialog.h"
#include "jianxpdf/converter.hpp"
#include "jianxpdf/job.hpp"
#include "jianxpdf/path_util.hpp"

namespace {

int failures = 0;

void check(bool cond, const QString& what) {
    // 描述本身也走当前语言，所以中英两套界面下打出来的日志都能看
    std::printf("[%s] %s\n", cond ? " OK " : "FAIL", what.toUtf8().constData());
    if (!cond) ++failures;
}

}  // namespace

int main(int argc, char** argv) {
    // 崩溃时缓冲里的日志会丢，冒烟一律直写（诊断友好）
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QApplication app(argc, argv);

    // 视图状态会写到 QSettings 的 INI 里；冒烟测试把它指到临时目录，
    // 免得覆盖用户真实布局，也让"重开一次"能拿到刚写下的状态
    const QString settingsDir = QDir::cleanPath(
        QDir::temp().filePath(QStringLiteral("jianxpdf-ui-smoke-settings")));
    QDir(settingsDir).removeRecursively();
    QDir().mkpath(settingsDir);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir);
    // 冒烟里会 close() 主窗口再造第二个来验证持久化，别让 Qt 因此直接退出进程
    app.setQuitOnLastWindowClosed(false);

    pw::Config config = pw::loadConfig(pw::fsPath("JianxPdf.ini"));
    auto converter = std::make_shared<pw::Converter>(config);
    auto jobs = std::make_shared<pw::JobQueue>(converter);

    const QString sample = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QString();
    const QStringList samples = sample.isEmpty() ? QStringList() : QStringList{sample};
    const QString password = argc > 2 ? QString::fromLocal8Bit(argv[2]) : QString();
    const QString dst = argc > 3 ? QString::fromLocal8Bit(argv[3]) : QString();
    const QString shotDir = argc > 4 ? QString::fromLocal8Bit(argv[4]) : QStringLiteral("ui-shots");

    // ---- 主窗口：菜单栏五项、停靠面板、工具栏、状态栏 ----
    MainWindow window(converter, jobs);
    window.show();

    // ---- 从「打开方式」/双击 PDF 启动：命令行路径要入列并直接预览 ----
    if (!sample.isEmpty()) {
        // 这一步会真的往列表里加文件，断言完立刻清空，后面的拖放用例要从空列表起步
        window.openFilesFromCommandLine(samples);
        const QString absolute = QFileInfo(sample).absoluteFilePath();
        const MainWindow::Session session = window.captureSession();
        check(session.files.contains(absolute), TR("命令行传入的 PDF 已进入待处理列表"));
        check(session.previewPath == absolute, TR("命令行传入的 PDF 被直接预览"));
        bool cleared = false;
        for (auto* action : window.findChildren<QAction*>()) {
            if (action->text() == TR("清空列表")) {
                action->trigger();
                cleared = true;
                break;
            }
        }
        check(cleared && window.captureSession().files.isEmpty(),
              TR("清空列表把命令行入列的文件移除了（后续用例复位）"));
    }

    // ---- 数字签名窗口：能构造、证书/落款/输出三类控件都在、按钮状态跟构建能力一致 ----
    if (!sample.isEmpty() && QFileInfo::exists(sample)) {
        SignatureDialog sigDlg(converter->pdfBackend(), sample);
        check(sigDlg.windowTitle().startsWith(TR("数字签名 — ")),
              TR("数字签名窗口标题带源文件名"));
        check(sigDlg.findChild<QLineEdit*>(QStringLiteral("pfxPath")) != nullptr,
              TR("数字签名窗口有证书路径输入框"));
        check(sigDlg.findChild<QLineEdit*>(QStringLiteral("pfxPassword")) != nullptr,
              TR("数字签名窗口有证书密码输入框（密码模式）"));
        auto* pageSpin = sigDlg.findChild<QSpinBox*>(QStringLiteral("signPage"));
        check(pageSpin != nullptr && pageSpin->maximum() >= 1,
              TR("数字签名窗口按文档页数限制页码"));
        auto* placementBox = sigDlg.findChild<QComboBox*>(QStringLiteral("signPlacement"));
        check(placementBox != nullptr && placementBox->count() == 5,
              TR("数字签名窗口有五个落款位置（四角 + 不可见）"));
        auto* signBtn = sigDlg.findChild<QPushButton*>(QStringLiteral("signButton"));
        check(signBtn != nullptr, TR("数字签名窗口有“签名并另存为”按钮"));
        check(sigDlg.findChild<QPushButton*>(QStringLiteral("verifySignatureButton")) != nullptr,
              TR("数字签名窗口有“验证签名”按钮"));
        auto* outputEdit = sigDlg.findChild<QLineEdit*>(QStringLiteral("signOutput"));
        check(outputEdit != nullptr && !outputEdit->text().isEmpty(),
              TR("数字签名窗口预填了“主名_已签名.pdf”输出路径"));
        check(sigDlg.findChild<QPlainTextEdit*>(QStringLiteral("signatureList")) != nullptr,
              TR("数字签名窗口有签名列表输出区"));
        if (signBtn != nullptr) {
            check(signBtn->isEnabled() == pw::signatureAvailable(nullptr),
                  TR("签名按钮只在构建带 OpenSSL 时可用"));
        }
    }

    check(window.menuBar()->actions().size() == 8,
          TR("主窗口有 8 个顶级菜单（文件/转换/PDF 工具/批量/编辑与批注/视图/帮助/语言）"));
    check(window.windowTitle().startsWith(TR("简牍Pdf")), TR("窗口标题以 简牍Pdf 开头"));
    check(!window.windowIcon().isNull(), TR("主窗口有 logo 图标（resources/icons.qrc 已编进二进制）"));
    check(!window.windowIcon().pixmap(32, 32).isNull(), TR("logo 能取到 32x32 的位图（任务栏/标题栏不空）"));
    // 顶部那排导航已经撤掉，全部挪到预览区右下角
    check(window.findChild<QToolBar*>() == nullptr, TR("顶部预览工具栏已移除（导航挪到预览区右下角）"));

    // 十个功能入口必须都在菜单里（原来那排按钮已撤掉，五个文档级工具各占一项）
    QStringList wanted{
        TR("开始转换…"), TR("合并 PDF…"), TR("拆分 PDF…"),
        TR("抽取页面…"), TR("页面编辑…"),
        TR("元数据…"), TR("加密 / 解密…"), TR("数字签名…"), TR("压缩…"),
        TR("水印…"), TR("红敏脱敏…"), TR("批量红敏脱敏…"),
        TR("图片转 PDF…"),
        TR("LibreOffice 下载…"),
        TR("添加文件…"), TR("清空列表"), TR("打印…"),
        TR("修改文字、图片…"), TR("注释批注…"), TR("添加超链接…"),
        TR("查找替换…"), TR("表单处理…")};
    QStringList actions;
    for (auto* a : window.findChildren<QAction*>()) actions << a->text();
    QStringList missing;
    for (const auto& w : wanted) {
        if (!actions.contains(w)) missing << w;
    }
    check(missing.isEmpty(), TR("十个功能入口 + 文件操作菜单项齐全"));
    if (!missing.isEmpty()) std::printf("       缺少: %s\n", missing.join(QStringLiteral(" / ")).toLocal8Bit().constData());
    // 旧的合并式窗口已拆掉，菜单里不应再出现"文档工具"
    check(!actions.contains(TR("文档工具…")), TR("PDF 工具菜单里不再有“文档工具…”"));

    // 手写签名归到 PDF 工具（紧挨数字签名），不再挂在编辑与批注下
    auto menuTexts = [](QMenu* m) {
        QStringList out;
        if (m == nullptr) return out;
        for (auto* a : m->actions()) out << a->text();
        return out;
    };
    QMenu* pdfMenuSmoke = nullptr;
    QMenu* editMenuSmoke = nullptr;
    for (auto* a : window.menuBar()->actions()) {
        QMenu* m = a->menu();
        if (m == nullptr) continue;
        if (a->text().startsWith(TR("PDF 工具"))) pdfMenuSmoke = m;
        if (m->objectName() == QStringLiteral("menuEditAnnot")) editMenuSmoke = m;
    }
    check(pdfMenuSmoke != nullptr && menuTexts(pdfMenuSmoke).contains(TR("手写签名…")),
          TR("PDF 工具菜单里有「手写签名…」"));
    check(editMenuSmoke != nullptr && !menuTexts(editMenuSmoke).contains(TR("手写签名…")),
          TR("编辑与批注菜单里不再有「手写签名…」"));
    check(editMenuSmoke != nullptr && menuTexts(editMenuSmoke).contains(TR("批注管理…")),
          TR("编辑与批注菜单里有「批注管理…」"));
    check(actions.contains(TR("关于 简牍Pdf…")), TR("帮助菜单里有“关于 简牍Pdf…”"));
    check(actions.contains(TR("检查更新…")), TR("帮助菜单里有“检查更新…”"));
    QAction* autoUpdate = nullptr;
    for (auto* a : window.findChildren<QAction*>()) {
        if (a->text() == TR("启动时自动检查更新")) autoUpdate = a;
    }
    check(autoUpdate != nullptr && autoUpdate->isCheckable(),
          TR("“启动时自动检查更新”是可勾选项"));
    if (autoUpdate != nullptr) {
        // 「永不再提示」= 关掉这个开关：必须落到 INI，重启后就不该再自动提示
        QSettings settings(QSettings::IniFormat, QSettings::UserScope,
                           QStringLiteral("JianxPdf"), QStringLiteral("JianxPdf"));
        autoUpdate->setChecked(false);
        check(settings.value(QStringLiteral("update/neverCheck")).toBool(),
              TR("关掉“启动时自动检查更新”会写进 INI（重启后不再自动提示）"));
        autoUpdate->setChecked(true);
        check(!settings.value(QStringLiteral("update/neverCheck")).toBool(),
              TR("重新勾上会撤掉 INI 里的“永不再提示”标记"));
    }
    check(QString::fromLatin1(JIANXPDF_APP_VERSION) == QStringLiteral("1.0.0"),
          TR("关于窗口写的版本号是 1.0.0"));

    // 版本检查只比版本号、不比字符串：v 前缀要忽略，"0.0.10" 要大于 "0.0.9"
    check(UpdateChecker::isNewer(QStringLiteral("v0.0.4"), QStringLiteral("0.0.3")),
          TR("版本号比较：v0.0.4 比 0.0.3 新"));
    check(!UpdateChecker::isNewer(QStringLiteral("V0.0.3"), QStringLiteral("0.0.3")),
          TR("版本号比较：V0.0.3 与 0.0.3 相同（不提示）"));
    check(!UpdateChecker::isNewer(QStringLiteral("0.0.2"), QStringLiteral("0.0.3")),
          TR("版本号比较：旧版本不会提示升级"));
    check(UpdateChecker::isNewer(QStringLiteral("0.0.10"), QStringLiteral("0.0.9")),
          TR("版本号比较：0.0.10 大于 0.0.9（不按字符串比）"));
    check(!UpdateChecker::isNewer(QStringLiteral("0.0.3-beta"), QStringLiteral("0.0.3")),
          TR("版本号比较：同号预发布版不算更新"));
    if (UpdateChecker::currentIsPrerelease()) {
        UpdateChecker::Release formal;
        formal.version = QStringLiteral("0.0.3");
        formal.prerelease = false;
        UpdateChecker::Release pre;
        pre.version = QStringLiteral("0.0.3");
        pre.prerelease = true;
        check(UpdateChecker::isUpgrade(formal, QStringLiteral("0.0.3")),
              TR("预发布版构建：同号正式版出现时提示切换"));
        check(!UpdateChecker::isUpgrade(pre, QStringLiteral("0.0.3")),
              TR("预发布版构建：同号预发布版不重复提示"));
    } else {
        // 稳定版构建也要收到更新的预发布版：仓库现在整批发的是 prerelease，
        // 一律挡掉就等于永远不提示。界面上会标注「预发布版」。
        UpdateChecker::Release newerPre;
        newerPre.version = QStringLiteral("0.0.4");
        newerPre.prerelease = true;
        check(UpdateChecker::isUpgrade(newerPre, QStringLiteral("0.0.3")),
              TR("稳定版构建：更新的预发布版同样提示（界面标注预发布版）"));
        UpdateChecker::Release samePre;
        samePre.version = QStringLiteral("0.0.3");
        samePre.prerelease = true;
        check(!UpdateChecker::isUpgrade(samePre, QStringLiteral("0.0.3")),
              TR("稳定版构建：同号预发布版不提示"));
    }

    // LibreOffice 下载：版本目录页解析取最大版本，安装包 URL 按官方命名规则拼
    {
        const QString indexHtml = QStringLiteral(
            "<a href=\"25.8.7/\">25.8.7/</a>"
            "<a href=\"26.2.7/\">26.2.7/</a>"
            "<a href=\"26.8.3/\">26.8.3/</a>");
        check(LibreOfficeDownloader::latestVersionFromIndex(indexHtml) == QStringLiteral("26.8.3"),
              TR("LibreOffice 版本解析取最大稳定版"));
        check(LibreOfficeDownloader::installerUrl(QStringLiteral("26.8.3"))
                  .endsWith(QStringLiteral(
                      "/26.8.3/win/x86_64/LibreOffice_26.8.3_Win_x86-64.msi")),
              TR("LibreOffice 安装包地址拼装正确"));
    }

    // 视图菜单是两级：文件列表（靠左/靠右）、日志窗口（显示/隐藏）
    auto* fileListMenu = window.findChild<QMenu*>(QStringLiteral("menuFileList"));
    auto* logMenu = window.findChild<QMenu*>(QStringLiteral("menuLogWindow"));
    check(fileListMenu != nullptr && logMenu != nullptr,
          TR("视图菜单下有“文件列表”“日志窗口”两个子菜单"));
    if (fileListMenu != nullptr) {
        QStringList items;
        for (auto* a : fileListMenu->actions()) {
            if (!a->isSeparator()) items << a->text();
        }
        check(items.contains(TR("靠左")) && items.contains(TR("靠右")),
              TR("文件列表子菜单有“靠左”“靠右”"));
        check(items.contains(TR("显示文件列表")), TR("文件列表子菜单保留“显示文件列表”"));
    }
    if (logMenu != nullptr) {
        QStringList items;
        for (auto* a : logMenu->actions()) {
            if (!a->isSeparator()) items << a->text();
        }
        check(items.contains(TR("显示")) && items.contains(TR("隐藏")),
              TR("日志窗口子菜单有“显示”“隐藏”"));
    }

    auto* dock = window.findChild<QDockWidget*>(QStringLiteral("fileDock"));
    check(dock != nullptr, TR("待处理文件是 QDockWidget"));
    if (dock != nullptr) {
        check(dock->allowedAreas() == (Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea),
              TR("停靠面板只允许左/右"));
        check(dock->findChild<QListWidget*>() != nullptr, TR("停靠面板里有文件列表"));
        auto* menuList = dock->findChild<QListWidget*>();
        check(menuList != nullptr && menuList->contextMenuPolicy() == Qt::CustomContextMenu,
              TR("待处理文件列表挂了右键菜单（删除/清空/重命名）"));
    }

    // ---- 拖放：主窗口任意位置拖入文件即入列，不支持的类型被忽略 ----
    check(window.acceptDrops(), TR("主窗口接受文件拖放"));
    if (!sample.isEmpty()) {
        QListWidget* fileList = dock != nullptr ? dock->findChild<QListWidget*>() : nullptr;
        if (fileList != nullptr) {
            const int before = fileList->count();
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(sample)});
            QDragEnterEvent enter(QPointF(30, 30), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(&window, &enter);
            check(enter.isAccepted(), TR("拖入 PDF 时窗口接受拖放"));

            QDropEvent drop(QPointF(30, 30), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(&window, &drop);
            check(fileList->count() == before + 1, TR("拖入的 PDF 进了待处理列表"));

            // 同一个文件再拖一次不应重复入列
            QDropEvent again(QPointF(30, 30), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(&window, &again);
            check(fileList->count() == before + 1, TR("重复拖入同一文件被去重"));

            // 不支持的类型（.ini）不会被加进列表，但要在日志里说一声
            QMimeData bad;
            bad.setUrls({QUrl::fromLocalFile(QStringLiteral("C:/Windows/win.ini"))});
            const int beforeBad = fileList->count();
            QDragEnterEvent badEnter(QPointF(30, 30), Qt::CopyAction, &bad, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(&window, &badEnter);
            check(badEnter.isAccepted(), TR("拖入任意本地文件时窗口进入可放置状态"));
            QDropEvent badDrop(QPointF(30, 30), Qt::CopyAction, &bad, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(&window, &badDrop);
            check(fileList->count() == beforeBad, TR("不支持的扩展名没有被加进列表"));
            auto* logView = window.findChild<QPlainTextEdit*>();
            check(logView != nullptr &&
                      logView->toPlainText().contains(
                          TR("忽略 %1 个不支持的文件（只收 pdf/docx/doc/odt/rtf/txt/xlsx/pptx）")
                              .arg(1)),
                  TR("不支持的文件在日志里有提示"));

            // 右键菜单真的能弹出来：投一个 contextMenuRequested，再在事件循环里把弹窗关掉
            bool menuSeen = false;
            QTimer::singleShot(30, [&menuSeen] {
                if (auto* pop = QApplication::activePopupWidget()) {
                    menuSeen = pop->inherits("QMenu");
                    pop->close();
                }
            });
            QTimer::singleShot(400, [] {
                if (auto* pop = QApplication::activePopupWidget()) pop->close();
            });
            QMetaObject::invokeMethod(fileList, "customContextMenuRequested", Qt::DirectConnection,
                                      Q_ARG(QPoint, fileList->viewport()->rect().center()));
            check(menuSeen, TR("待处理文件列表的右键菜单真的弹出来了"));
        }
    }

    // ---- 三个新对话框：构造 + 关键控件 + 默认值 ----
    auto merge = std::make_unique<MergeDialog>(samples, converter->pdfBackend());
    check(merge->findChild<QListWidget*>(QStringLiteral("mergeList")) != nullptr, TR("合并窗口有文件列表"));
    auto* mergeDrop = merge->findChild<DropListWidget*>(QStringLiteral("mergeList"));
    check(mergeDrop != nullptr && mergeDrop->acceptDrops(), TR("合并窗口的列表接受拖入 PDF"));

    // 真的把第二个 PDF 投进合并列表的 viewport，确认 DropListWidget 的 dropEvent 链路通
    if (mergeDrop != nullptr && !sample.isEmpty()) {
        const QFileInfo sampleInfo(sample);
        QString second = sampleInfo.absolutePath() + QStringLiteral("/fw8ben.pdf");
        // 样本本身就叫 fw8ben.pdf 时换一个文件，否则等于把同一个文件再拖一次，
        // DropListWidget 会去重，这条断言会假失败
        if (second == sampleInfo.absoluteFilePath()) {
            second = sampleInfo.absolutePath() + QStringLiteral("/iw8ben.pdf");
        }
        if (QFileInfo::exists(second)) {
            const int before = mergeDrop->count();
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(second)});
            QDragEnterEvent enter(QPointF(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(mergeDrop->viewport(), &enter);
            QDropEvent drop(QPointF(10, 10), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(mergeDrop->viewport(), &drop);
            check(mergeDrop->count() == before + 1, TR("把 PDF 拖进合并列表后真的多了一项"));
        }
    }
    check(merge->findChild<QLineEdit*>(QStringLiteral("mergeOutput")) != nullptr, TR("合并窗口有输出路径框"));
    if (!samples.isEmpty()) check(!merge->outputPath().isEmpty(), TR("合并默认输出路径非空"));

    auto extract = std::make_unique<ExtractDialog>(converter->pdfBackend(), samples, sample, nullptr);
    check(extract->findChild<QComboBox*>(QStringLiteral("sourceCombo")) != nullptr, TR("抽取窗口有源文件下拉"));
    check(merge->findChild<QProgressBar*>(QStringLiteral("mergeProgress")) != nullptr,
          TR("合并窗口有进度条"));
    check(extract->findChild<QProgressBar*>(QStringLiteral("extractProgress")) != nullptr,
          TR("抽取窗口有进度条"));
    if (!samples.isEmpty()) check(!extract->outputPath().isEmpty(), TR("抽取默认输出路径非空"));

    // 抽取窗口的实时校验：合法范围要算出页数，越界要当场报错。
    // ExtractDialog 自己不带密码（和真实界面一致），所以先用空密码探一次页数：
    // 读到页数才验证"合法范围"，读不到（加密件）时验证"必须拦住"。
    int extractablePages = 0;
    if (!sample.isEmpty()) {
        auto probe = converter->pdfBackend()->open(pw::fsPath(sample.toUtf8().toStdString()),
                                                   std::string());
        if (probe.ok()) extractablePages = probe.value()->info().pageCount;
    }
    auto* specEdit = extract->findChild<QLineEdit*>(QStringLiteral("specEdit"));
    auto* hint = extract->findChild<QLabel*>(QStringLiteral("hintLabel"));
    check(specEdit != nullptr && hint != nullptr, TR("抽取窗口有页码框与提示行"));
    if (specEdit != nullptr && hint != nullptr && !samples.isEmpty()) {
        if (extractablePages >= 2) {
            specEdit->setText(QStringLiteral("1-2"));
            // 文案整句是 TR("共 %1 页，将抽取 %2 页（%3）")，数字随语言不变：查数字即可
            check(hint->text().contains(QString::number(extractablePages)) &&
                      hint->text().contains(QString::number(2)),
                  TR("合法范围算对了页数（1-2 -> 2 页）"));
            check(extract->pages().size() == 2, TR("抽取窗口缓存了 2 个 0 基页码"));
        }
        specEdit->setText(QStringLiteral("1-99999"));
        check(hint->text().startsWith(TR("页码范围无效：")),
              extractablePages >= 2 ? TR("越界范围被当场拦下") : TR("读不到页数时范围被拦下"));
        check(extract->pages().empty(), TR("拦下时清空已缓存页码"));
    }

    // 混一个 .docx，验证"目标格式"切换时摘要按真实文件类型给出提示
    QStringList convertFiles = samples;
    if (!sample.isEmpty()) {
        const QFileInfo fi(sample);
        convertFiles << (fi.absolutePath() + QLatin1Char('/') + fi.completeBaseName() + QStringLiteral(".docx"));
    }
    // 真正的转换在下面单独用一条临时队列跑；这里只校验参数与摘要
    auto convert = std::make_unique<ConvertDialog>(convertFiles, jobs);
    check(convert->findChild<QProgressBar*>(QStringLiteral("convertProgress")) != nullptr,
          TR("转换窗口有进度条"));
    auto* format = convert->findChild<QComboBox*>(QStringLiteral("formatCombo"));
    check(format != nullptr && format->count() == 2, TR("目标格式下拉 2 项"));
    auto* summary = convert->findChild<QLabel*>(QStringLiteral("summaryLabel"));
    auto* officeNotice = convert->findChild<QLabel*>(QStringLiteral("convertOfficeNotice"));
    if (!converter->officeAvailable()) {
        check(officeNotice != nullptr && officeNotice->text().contains(TR("没有 LibreOffice")),
              TR("没有 LibreOffice 时转换窗口顶部给出提示"));
    }
    if (summary != nullptr && convertFiles.size() == 2) {
        int pdfCount = 0;
        for (const auto& f : convertFiles) {
            if (QFileInfo(f).suffix().compare(QStringLiteral("pdf"), Qt::CaseInsensitive) == 0)
                ++pdfCount;
        }
        check(format->currentData().toString() == QStringLiteral("docx"),
              TR("转换窗口默认目标是 PDF 转 Word"));
        check(summary->text().contains(TR(" 只有 PDF 能转 docx，这 %1 个非 PDF 文件会被跳过。")
                                           .arg(convertFiles.size() - pdfCount)),
              TR("默认 docx 目标提示非 PDF 会被跳过"));
        format->setCurrentIndex(0);
        check(summary->text().contains(
                  TR(" 转 pdf 时这 %1 个 PDF 会被跳过（它们已经是 PDF）。").arg(pdfCount)),
              TR("切到 pdf 时摘要跟着变"));
        format->setCurrentIndex(1);
    }

    // 转换窗口：列表能收拖入、有 0–100 进度条；真跑一遍 pdf -> docx，进度要能收到 100%
    if (!sample.isEmpty()) {
        const QString convOut = QDir::temp().filePath(QStringLiteral("jianxpdf-convert-dialog-smoke"));
        QDir(convOut).removeRecursively();
        QDir().mkpath(convOut);

        // 单独一条队列：别把这一轮的 Done 任务混进后面"6 个并行任务"的计数里
        auto convJobs = std::make_shared<pw::JobQueue>(converter);
        auto dlg = std::make_unique<ConvertDialog>(QStringList{sample}, convJobs);
        auto* dlgList = dlg->findChild<DropListWidget*>(QStringLiteral("convertFileList"));
        check(dlgList != nullptr && dlgList->acceptDrops(), TR("转换窗口的列表接受拖入文件"));
        auto* dlgFmt = dlg->findChild<QComboBox*>(QStringLiteral("formatCombo"));
        auto* dlgOutDir = dlg->findChild<QLineEdit*>(QStringLiteral("convertOutDir"));
        auto* dlgStart = dlg->findChild<QPushButton*>(QStringLiteral("convertStartButton"));
        auto* dlgProgress = dlg->findChild<QProgressBar*>(QStringLiteral("convertProgress"));
        auto* dlgStatus = dlg->findChild<QLabel*>(QStringLiteral("convertStatus"));
        check(dlgProgress != nullptr && dlgProgress->minimum() == 0 && dlgProgress->maximum() == 100,
              TR("转换窗口有 0–100 的进度条"));
        if (dlgFmt != nullptr && dlgOutDir != nullptr && dlgStart != nullptr &&
            dlgProgress != nullptr && dlgStatus != nullptr) {
            if (!converter->officeAvailable()) {
                // 「转换」窗口也要拦：目标 pdf 时点开始应直接报「没有 LibreOffice」
                QString boxTitle;
                QString boxText;
                QTimer::singleShot(0, [&] {
                    if (auto* box = qobject_cast<QMessageBox*>(
                            QApplication::activeModalWidget())) {
                        boxTitle = box->windowTitle();
                        boxText = box->text();
                        box->accept();
                    }
                });
                dlgFmt->setCurrentIndex(0);   // pdf
                dlgOutDir->setText(convOut);
                dlgStart->click();
                check(boxTitle == TR("没有 LibreOffice")
                          && boxText.contains(TR("没有 LibreOffice")),
                      TR("转换窗口无 LibreOffice 时点开始转换直接报错"));
                check(dlgStart->isEnabled(), TR("报错后转换窗口没有提交任务"));
            }
            dlgFmt->setCurrentIndex(1);   // docx
            dlgOutDir->setText(convOut);
            dlgStart->click();
            // 转换中「开始转换」是禁用的，等到它重新可点就说明这一轮已经收尾
            QElapsedTimer timer;
            timer.start();
            while (timer.elapsed() < 120000 && !dlgStart->isEnabled()) {
                QApplication::processEvents();
                QThread::msleep(10);
            }
            check(dlgProgress->value() == 100, TR("转换跑完后进度条到 100%"));
            // 统计行现在是带颜色的富文本，去标签后再比文字
            const QString plain = QTextDocumentFragment::fromHtml(dlgStatus->text()).toPlainText();
            check(plain.startsWith(TR("全部完成：")), TR("转换结束后给出成功/失败统计"));
            const QString produced =
                QDir(convOut).filePath(QFileInfo(sample).completeBaseName() + QStringLiteral(".docx"));
            check(QFileInfo::exists(produced), TR("转换窗口的产物写到输出目录"));
        }
    }

    // ---- 页面编辑器 / 五个文档级工具窗口 ----
    std::unique_ptr<PageEditorDialog> editor;
    std::unique_ptr<MetadataDialog> metaDlg;
    std::unique_ptr<SecurityDialog> secDlg;
    std::unique_ptr<CompressDialog> cmpDlg;
    std::unique_ptr<WatermarkDialog> wmDlg;
    std::unique_ptr<RedactDialog> redactDlg;
    std::unique_ptr<ImageToPdfDialog> imgDlg;
    std::unique_ptr<OcrDialog> ocrDlg;
    std::unique_ptr<AnnotDialog> annotDlg;
    std::unique_ptr<LinkDialog> linkDlg;
    std::unique_ptr<FindReplaceDialog> findDlg;
    std::unique_ptr<ReplaceImageDialog> imgReplaceDlg;
    std::unique_ptr<FormDialog> formDlg;
    std::unique_ptr<SignImageDialog> signImageDlg;
    if (!samples.isEmpty()) {
        editor = std::make_unique<PageEditorDialog>(converter->pdfBackend(), sample, nullptr, QString(), nullptr);
        auto splitDlg = std::make_unique<SplitDialog>(converter->pdfBackend(), sample, nullptr);
        metaDlg = std::make_unique<MetadataDialog>(converter->pdfBackend(), sample, nullptr);
        secDlg = std::make_unique<SecurityDialog>(converter->pdfBackend(), sample, nullptr);
        cmpDlg = std::make_unique<CompressDialog>(converter->pdfBackend(), sample, nullptr);
        wmDlg = std::make_unique<WatermarkDialog>(converter->pdfBackend(), sample, nullptr);
        redactDlg = std::make_unique<RedactDialog>(converter->pdfBackend(), sample, nullptr);
        imgDlg = std::make_unique<ImageToPdfDialog>(converter->pdfBackend(),
                                                    QFileInfo(sample).absolutePath(), nullptr);
        ocrDlg = std::make_unique<OcrDialog>(converter->pdfBackend(), sample, nullptr);
        // 这几个窗口要拿到真实预览控件，框选链路才测得到（真实程序里 MainWindow 也是这么传的）
        auto* smokeViewer = window.findChild<PdfViewWidget*>();
        annotDlg = std::make_unique<AnnotDialog>(converter->pdfBackend(), sample, smokeViewer, nullptr);
        linkDlg = std::make_unique<LinkDialog>(converter->pdfBackend(), sample, smokeViewer, nullptr);
        findDlg = std::make_unique<FindReplaceDialog>(converter->pdfBackend(), sample, nullptr);
        imgReplaceDlg =
            std::make_unique<ReplaceImageDialog>(converter->pdfBackend(), sample, smokeViewer, nullptr);
        formDlg = std::make_unique<FormDialog>(converter->pdfBackend(), sample, smokeViewer, nullptr);
        signImageDlg =
            std::make_unique<SignImageDialog>(converter->pdfBackend(), sample, smokeViewer, nullptr);
        // 批注管理窗口：先造一条批注，再确认列表真的能把它读出来
        {
            const QString annotDir = dst.isEmpty() ? QDir::tempPath() : dst;
            const QString annotPdf = QDir(annotDir).filePath(QStringLiteral("ui_smoke_annot.pdf"));
            pw::AnnotSpec sp;
            sp.kind = pw::AnnotKind::Square;
            sp.page = 0;
            sp.rect.x0 = 40.0;
            sp.rect.y0 = 60.0;
            sp.rect.x1 = 160.0;
            sp.rect.y1 = 140.0;
            sp.colorHex = "#E03131";
            sp.text = QStringLiteral("矩形备注").toStdString();
            const pw::Status annotSt = converter->pdfBackend()->annotate(
                pw::fsPath(sample.toUtf8().toStdString()),
                pw::fsPath(annotPdf.toUtf8().toStdString()), {sp});
            check(annotSt.ok(), TR("为批注管理测试造一条矩形批注"));
            AnnotManagerDialog mgr(converter->pdfBackend(), annotPdf, smokeViewer, nullptr);
            auto* mgrTable = mgr.findChild<QTableWidget*>(QStringLiteral("annotManagerTable"));
            check(mgrTable != nullptr && mgrTable->rowCount() == 1,
                  TR("批注管理窗口列出了 1 条批注"));
            check(mgrTable != nullptr && mgrTable->item(0, 4) != nullptr &&
                      mgrTable->item(0, 4)->text() == QStringLiteral("矩形备注"),
                  TR("矩形批注的注释文字也列出来了"));
            auto* mgrText = mgr.findChild<QPlainTextEdit*>(QStringLiteral("annotManagerText"));
            check(mgrText != nullptr && mgrText->isEnabled(),
                  TR("非文本类批注也能改内容"));
            check(mgr.findChild<QPushButton*>(QStringLiteral("annotManagerApply")) != nullptr &&
                      mgr.findChild<QPushButton*>(QStringLiteral("annotManagerDelete")) != nullptr,
                  TR("批注管理窗口有「修改并另存为」与「删除」按钮"));
            check(mgr.findChild<QDoubleSpinBox*>(QStringLiteral("annotManagerX0")) != nullptr,
                  TR("批注管理窗口有矩形坐标输入"));
            // 截一张图当视觉证据，顺便验证布局没被新增字段挤坏
            mgr.resize(760, 640);
            mgr.show();
            QApplication::processEvents();
            QApplication::processEvents();
            const QPixmap mgrShot = mgr.grab();
            check(mgrShot.save(QDir(annotDir).filePath(QStringLiteral("annot-manager.png")), "PNG"),
                  TR("截图批注管理窗口（%1x%2）").arg(mgrShot.width()).arg(mgrShot.height()));
            mgr.hide();
        }
        check(editor != nullptr, TR("页面编辑器构造成功"));
        // 「合并选中页」：选不够两页时只弹提示，不该直接弹保存对话框
        if (editor != nullptr) {
            auto* mergeBtn = editor->findChild<QPushButton*>(QStringLiteral("pageEditorMergeButton"));
            check(mergeBtn != nullptr && mergeBtn->text().contains(TR("合并选中页…")),
                  TR("页面编辑器有「合并选中页」按钮"));
            auto* pageList = editor->findChild<QListWidget*>();
            check(pageList != nullptr && pageList->count() > 0, TR("页面编辑器的页列表有页"));
            QString boxTitle;
            QString boxText;
            QTimer::singleShot(0, [&] {
                if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                    boxTitle = box->windowTitle();
                    boxText = box->text();
                    box->accept();
                }
            });
            if (pageList != nullptr) pageList->clearSelection();
            if (mergeBtn != nullptr) mergeBtn->click();
            check(boxTitle == TR("未选中足够页面") &&
                      boxText.contains(TR("合并至少需要 2 页：先在左边列表里按住 Ctrl 选中几页，再点「合并选中页」。")),
                  TR("没选够两页时点「合并选中页」只弹提示"));
        }
        // PDF 工具菜单下的每个窗口都要有进度条，避免以后新加窗口漏掉
        struct ProgCase { QWidget* dlg; const char* name; const char* label; };
        const ProgCase progCases[] = {
            {editor.get(), "pageEditorProgress", "页面编辑"},
            {splitDlg.get(), "splitProgress", "拆分"},
            {metaDlg.get(), "metadataProgress", "元数据"},
            {secDlg.get(), "securityProgress", "加解密"},
            {cmpDlg.get(), "compressProgress", "压缩"},
            {wmDlg.get(), "watermarkProgress", "水印"},
            {redactDlg.get(), "redactProgress", "红敏脱敏"},
            {imgDlg.get(), "imageToPdfProgress", "图片转 PDF"},
            {ocrDlg.get(), "ocrProgress", "OCR"},
        };
        for (const auto& c : progCases) {
            check(c.dlg->findChild<QProgressBar*>(QString::fromLatin1(c.name)) != nullptr,
                  TR("%1窗口有进度条").arg(QString::fromUtf8(c.label)));
        }
        // 统计行必须整行加粗，且三种结果各用蓝/红/绿
        const QString fancy = resultSummaryHtml(2, 1, 3);
        check(fancy.startsWith(QStringLiteral("<b>")) && fancy.endsWith(QStringLiteral("</b>")) &&
                  fancy.contains(QStringLiteral("#1565C0")) &&
                  fancy.contains(QStringLiteral("#C62828")) &&
                  fancy.contains(QStringLiteral("#2E7D32")),
              TR("结果统计行整行加粗并按蓝/红/绿分色"));
        check(metaDlg->findChild<QLineEdit*>(QStringLiteral("metaTitle")) != nullptr, TR("元数据窗口有标题输入框"));
        check(secDlg->findChild<QLineEdit*>(QStringLiteral("userPassword")) != nullptr, TR("加解密窗口有打开密码输入框"));
        check(cmpDlg->findChild<QLabel*>() != nullptr, TR("压缩窗口显示源文件大小"));
        check(wmDlg->findChild<QLineEdit*>(QStringLiteral("watermarkText")) != nullptr, TR("水印窗口有文字输入框"));
        auto* wmPos = wmDlg->findChild<QComboBox*>(QStringLiteral("watermarkPosition"));
        check(wmPos != nullptr && wmPos->count() == 12, TR("文字水印有 12 种位置可选"));
        check(wmPos != nullptr && wmPos->itemData(0).toString() == QStringLiteral("tile-horizontal"),
              TR("位置下拉第一项是「水平平铺（铺满整页）」"));
        check(wmPos != nullptr && wmPos->itemData(1).toString() == QStringLiteral("tile-diagonal"),
              TR("位置下拉第二项是「斜向 45° 铺满」"));
        check(wmPos != nullptr && wmPos->currentData().toString() == QStringLiteral("top-left"),
              TR("位置默认左上角"));
        auto* wmTabs = wmDlg->findChild<QTabWidget*>(QStringLiteral("watermarkTabs"));
        check(wmTabs != nullptr && wmTabs->count() == 2, TR("水印窗口有文字/图片两个页签"));
        check(wmDlg->findChild<QLineEdit*>(QStringLiteral("watermarkImage")) != nullptr, TR("水印窗口有图片路径框"));
        check(wmDlg->findChild<QDoubleSpinBox*>(QStringLiteral("watermarkScale")) != nullptr, TR("水印窗口有图片宽度比例"));
        check(wmDlg->findChild<QCheckBox*>(QStringLiteral("watermarkTile")) != nullptr, TR("水印窗口有网格平铺开关"));
        check(wmDlg->findChild<QDoubleSpinBox*>(QStringLiteral("watermarkOpacity")) != nullptr, TR("两种水印共用不透明度"));
        {
            const char* kinds[] = {"redactPhoneCheck",   "redactIdCardCheck",
                                   "redactBankCardCheck", "redactPassportCheck",
                                   "redactEmailCheck",    "redactAddressCheck"};
            int checkedKinds = 0;
            for (const char* name : kinds) {
                auto* cb = redactDlg->findChild<QCheckBox*>(QString::fromLatin1(name));
                if (cb != nullptr && cb->isChecked()) ++checkedKinds;
            }
            check(checkedKinds == 6, TR("红敏脱敏六类复选框都在且默认全选"));
            auto* redactOut = redactDlg->findChild<QLineEdit*>(QStringLiteral("redactOutput"));
            check(redactOut != nullptr && redactOut->text().contains(TR("_脱敏")),
                  TR("红敏脱敏默认输出名带 _脱敏 后缀"));
        }
        check(imgDlg->findChild<QListWidget*>(QStringLiteral("imageList")) != nullptr, TR("图片转 PDF 窗口有图片列表"));
        auto* imgDrop = imgDlg->findChild<DropListWidget*>(QStringLiteral("imageList"));
        check(imgDrop != nullptr && imgDrop->acceptDrops(), TR("图片转 PDF 窗口的列表接受拖入图片"));
        check(ocrDlg->findChild<QComboBox*>(QStringLiteral("ocrLanguageCombo")) != nullptr,
              TR("OCR 窗口有识别语言下拉"));
        auto* ocrLang = ocrDlg->findChild<QComboBox*>(QStringLiteral("ocrLanguageCombo"));
        check(ocrLang != nullptr && ocrLang->count() >= 2,
              TR("语言下拉里有“自动”和至少一个真实语言"));
        check(ocrDlg->findChild<QCheckBox*>(QStringLiteral("ocrPdfCheck")) != nullptr &&
                  ocrDlg->findChild<QCheckBox*>(QStringLiteral("ocrTxtCheck")) != nullptr,
              TR("OCR 窗口有“可检索 PDF / 纯文本”两个开关"));
        auto* ocrPdfEdit = ocrDlg->findChild<QLineEdit*>(QStringLiteral("ocrPdfOutput"));
        check(ocrPdfEdit != nullptr && ocrPdfEdit->text().contains(TR("_可检索")),
              TR("OCR 默认输出名带 _可检索 后缀"));
        check(ocrDlg->findChild<QLabel*>(QStringLiteral("ocrEngineLabel")) != nullptr,
              TR("OCR 窗口显示引擎能力（可用语言/不可用原因）"));
        check(ocrDlg->findChild<QPushButton*>(QStringLiteral("ocrStartButton")) != nullptr,
              TR("OCR 窗口有开始识别按钮"));

        // ---- 手写签名窗口：手写板能落笔、导出透明底、默认落位可用 ----
        {
            auto* pad = signImageDlg->findChild<SignaturePad*>(QStringLiteral("signaturePad"));
            auto* tabs = signImageDlg->findChild<QTabWidget*>(QStringLiteral("signImageTabs"));
            check(pad != nullptr, TR("手写签名窗口有手写板"));
            check(tabs != nullptr && tabs->count() == 2, TR("手写签名有「手写 / 导入图片」两个页签"));
            check(signImageDlg->findChild<QPushButton*>(QStringLiteral("signPickRect")) != nullptr,
                  TR("手写签名选区行有「在预览里框选」按钮"));
            check(signImageDlg->findChild<QPushButton*>(QStringLiteral("signApply")) != nullptr,
                  TR("手写签名窗口有插入按钮"));
            auto* x0 = signImageDlg->findChild<QDoubleSpinBox*>(QStringLiteral("signX0"));
            auto* x1 = signImageDlg->findChild<QDoubleSpinBox*>(QStringLiteral("signX1"));
            auto* y1 = signImageDlg->findChild<QDoubleSpinBox*>(QStringLiteral("signY1"));
            check(x0 != nullptr && x1 != nullptr && y1 != nullptr && x1->value() > x0->value() &&
                      y1->value() > 0.0,
                  TR("手写签名默认给了非空的落位选区"));

            if (pad != nullptr) {
                const QPointF start(30, 90);
                QMouseEvent press(QEvent::MouseButtonPress, start, pad->mapToGlobal(start),
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(pad, &press);
                for (const QPointF& p : {QPointF(80, 60), QPointF(140, 100), QPointF(200, 70)}) {
                    QMouseEvent move(QEvent::MouseMove, p, pad->mapToGlobal(p), Qt::NoButton,
                                     Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(pad, &move);
                }
                QMouseEvent release(QEvent::MouseButtonRelease, QPointF(200, 70),
                                    pad->mapToGlobal(QPointF(200, 70)), Qt::LeftButton,
                                    Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(pad, &release);
                check(!pad->isEmpty() && pad->strokeCount() == 1, TR("在手写板上拖一笔能被记下来"));

                const QImage ink = pad->toImage();
                check(!ink.isNull() && ink.hasAlphaChannel(), TR("手写签名导出带透明通道"));
                // 导出按 4 倍分辨率画，所以不能直接跟控件像素比；只要明显小于整块板（4 倍）就说明裁剪生效
                check(ink.width() < pad->width() * 4 && ink.height() < pad->height() * 4,
                      TR("导出图按笔迹裁剪，不带整块空白"));
                check(qAlpha(ink.pixel(0, 0)) == 0, TR("导出图四角是透明的"));

                pad->undoStroke();
                check(pad->isEmpty(), TR("撤销一笔后手写板回到空白"));
            }

            // 截一张图，方便人眼核查布局（和主窗口/打印窗口的截图同一套 shotDir）
            signImageDlg->show();
            QApplication::processEvents();
            QDir().mkpath(shotDir);
            check(signImageDlg->grab().save(
                      QDir(shotDir).filePath(QStringLiteral("sign-image-dialog.png")), "PNG"),
                  TR("手写签名窗口截了图"));
            signImageDlg->hide();

            // 选区行的框选按钮：点下去窗口藏起来 + 预览进入框选态，框完把四个坐标回填
            if (x0 != nullptr && smokeViewer != nullptr &&
                signImageDlg->findChild<QPushButton*>(QStringLiteral("signPickRect")) != nullptr) {
                signImageDlg->show();
                QApplication::processEvents();
                signImageDlg->findChild<QPushButton*>(QStringLiteral("signPickRect"))->click();
                check(signImageDlg->isHidden(), TR("点框选按钮后签名窗口先收起来"));
                check(smokeViewer->isSelectMode(), TR("点框选按钮后预览进入框选态"));

                smokeViewer->rectSelected(2, QRectF(100.0, 220.0, 200.0, 60.0));
                QApplication::processEvents();
                auto* y0 = signImageDlg->findChild<QDoubleSpinBox*>(QStringLiteral("signY0"));
                auto* page = signImageDlg->findChild<QSpinBox*>(QStringLiteral("signPage"));
                check(x0->value() == 100.0 && y0 != nullptr && y0->value() == 220.0 &&
                          x1->value() == 300.0 && y1->value() == 280.0,
                      TR("框选后四个坐标自动回填"));
                check(page != nullptr && page->value() == 2, TR("框选后页码跟着回到第 2 页"));
                check(!signImageDlg->isHidden() && !smokeViewer->isSelectMode(),
                      TR("框选完签名窗口自己回来、预览退出框选态"));
                signImageDlg->hide();
            }
        }

        // ---- 打印窗口：打印机能力 + 实时预览 ----
        auto printDoc = converter->pdfBackend()->open(pw::fsPath(sample.toUtf8().toStdString()));
        check(printDoc.ok(), TR("打印用的 PDF 能打开"));
        if (printDoc.ok()) {
            auto printDlg = std::make_unique<PrintDialog>(printDoc.value(), sample, 1, 0, nullptr);
            auto* printerCombo = printDlg->findChild<QComboBox*>(QStringLiteral("printPrinter"));
            auto* paperCombo = printDlg->findChild<QComboBox*>(QStringLiteral("printPaper"));
            auto* scaling = printDlg->findChild<QComboBox*>(QStringLiteral("printScaling"));
            auto* preview = printDlg->findChild<QPrintPreviewWidget*>(QStringLiteral("printPreview"));
            auto* submit = printDlg->findChild<QPushButton*>(QStringLiteral("printSubmit"));
            const bool hasPrinter =
                printerCombo != nullptr && !printerCombo->currentData().toString().isEmpty();
            check(printerCombo != nullptr, TR("打印窗口列出了本机打印机"));
            check(paperCombo != nullptr && scaling != nullptr && preview != nullptr && submit != nullptr,
                  TR("打印窗口有纸张/缩放/预览/打印按钮"));
            if (hasPrinter) {
                check(paperCombo->count() > 0, TR("纸张下拉列出了驱动支持的尺寸"));
                check(scaling->count() == 3, TR("缩放有「适合/实际/自定义」三档"));
                // 首次预览是 singleShot(0) 生成的，这里转一圈事件循环让它真跑起来
                printDlg->show();
                QApplication::processEvents();
                QApplication::processEvents();
                check(preview->pageCount() == printDoc.value()->info().pageCount,
                      TR("打印预览生成了与文档页数一致的页面"));
                check(submit->isEnabled(), TR("有效页码时打印按钮可用"));
            }
            QDir().mkpath(shotDir);
            const QString printShot = QDir(shotDir).filePath(QStringLiteral("print-dialog.png"));
            const QPixmap printPixmap = printDlg->grab();
            check(printPixmap.save(printShot, "PNG"),
                  TR("截图 %1（%2x%3）").arg(printShot).arg(printPixmap.width()).arg(printPixmap.height()));
            printDlg->hide();
        }

        // ---- 编辑与批注：5 个窗口的关键控件都在 ----
        auto* annotKind = annotDlg->findChild<QComboBox*>(QStringLiteral("annotKind"));
        check(annotKind != nullptr && annotKind->count() == 11,
              TR("批注窗口有 11 种批注类型（高亮/下划线/删除线/波浪线/便签/文本框/手绘/矩形/圆形/线条/印章）"));
        check(annotDlg->findChild<QComboBox*>(QStringLiteral("annotFill")) != nullptr,
              TR("批注窗口有填充色下拉（矩形/圆形用）"));
        check(annotDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotBorder")) != nullptr,
              TR("批注窗口有线宽输入"));
        check(annotDlg->findChild<QLineEdit*>(QStringLiteral("annotStamp")) != nullptr &&
                  annotDlg->findChild<QLineEdit*>(QStringLiteral("annotStampImage")) != nullptr,
              TR("批注窗口有印章名与印章图"));
        check(annotDlg->findChild<QPushButton*>(QStringLiteral("annotInkPick")) != nullptr,
              TR("批注窗口有「在预览里手绘」按钮"));
        check(annotDlg->findChild<QPlainTextEdit*>(QStringLiteral("annotText")) != nullptr,
              TR("批注窗口有内容输入框（便签/文本框用）"));
        check(annotDlg->findChild<QPushButton*>(QStringLiteral("annotPick")) != nullptr,
              TR("批注窗口有「在预览里框选位置」按钮"));
        {
            // 切类型时，只有这一种用得上的附加字段才出现
            annotDlg->show();
            QApplication::processEvents();
            auto* stampEdit = annotDlg->findChild<QLineEdit*>(QStringLiteral("annotStamp"));
            auto* fillCombo = annotDlg->findChild<QComboBox*>(QStringLiteral("annotFill"));
            const int stampIndex = annotKind->findText(TR("印章"));
            const int squareIndex = annotKind->findText(TR("矩形"));
            if (stampIndex >= 0) annotKind->setCurrentIndex(stampIndex);
            QApplication::processEvents();
            check(stampEdit != nullptr && stampEdit->isVisible(), TR("选「印章」后章名输入出现"));
            if (squareIndex >= 0) annotKind->setCurrentIndex(squareIndex);
            QApplication::processEvents();
            check(fillCombo != nullptr && fillCombo->isVisible(), TR("选「矩形」后填充色出现"));
            check(stampEdit != nullptr && !stampEdit->isVisible(), TR("切回「矩形」后章名输入收起"));
            annotKind->setCurrentIndex(0);
            QApplication::processEvents();
        }
        {
            // 加批注不再弹「另存为」：直接写草稿并发 annotAdded，由主窗口统一保存
            QString addedTarget;
            QString addedOutput;
            QObject::connect(annotDlg.get(), &AnnotDialog::annotAdded, annotDlg.get(),
                             [&](const QString& target, const QString& output, int) {
                                 addedTarget = target;
                                 addedOutput = output;
                             });
            auto* kind = annotDlg->findChild<QComboBox*>(QStringLiteral("annotKind"));
            auto* ax0 = annotDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotX0"));
            auto* ay0 = annotDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotY0"));
            auto* ax1 = annotDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotX1"));
            auto* ay1 = annotDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotY1"));
            const int squareIndex = kind != nullptr ? kind->findText(TR("矩形")) : -1;
            if (kind != nullptr && squareIndex >= 0) kind->setCurrentIndex(squareIndex);
            if (ax0 != nullptr) ax0->setValue(50.0);
            if (ay0 != nullptr) ay0->setValue(60.0);
            if (ax1 != nullptr) ax1->setValue(200.0);
            if (ay1 != nullptr) ay1->setValue(160.0);
            auto* apply = annotDlg->findChild<QPushButton*>(QStringLiteral("annotApply"));
            check(apply != nullptr && apply->text() == TR("添加批注"),
                  TR("批注窗口的按钮改成「添加批注」（不再立刻另存为）"));
            if (apply != nullptr) {
                apply->click();
                QApplication::processEvents();
            }
            check(!addedOutput.isEmpty() && QFileInfo::exists(addedOutput),
                  TR("加批注直接写入临时草稿（不弹文件对话框）"));
            check(addedTarget == sample, TR("草稿记着真正的保存目标（原文件）"));
            if (!addedOutput.isEmpty()) {
                auto listed = converter->pdfBackend()->listAnnotations(
                    pw::fsPath(addedOutput.toUtf8().toStdString()));
                check(listed.ok() && listed.value().size() == 1,
                      TR("草稿里已经有这条批注"));
                QFile::remove(addedOutput);
            }
            // 后面还有框选用例，要把窗口的源换回样本文件
            annotDlg->resetSource(sample);
        }
        {
            // 新加了填充/线宽/印章/手绘，窗口变高了：截一张图确认字段没被挤掉
            annotDlg->resize(700, 720);
            annotDlg->show();
            QApplication::processEvents();
            QApplication::processEvents();
            const QPixmap annotShot = annotDlg->grab();
            check(annotShot.save(QDir(shotDir).filePath(QStringLiteral("annot-dialog.png")), "PNG"),
                  TR("截图批注窗口（%1x%2）").arg(annotShot.width()).arg(annotShot.height()));
            annotDlg->hide();
        }
        check(linkDlg->findChild<QLineEdit*>(QStringLiteral("linkUri")) != nullptr,
              TR("超链接窗口有目标地址框"));
        check(linkDlg->findChild<QSpinBox*>(QStringLiteral("linkPage")) != nullptr,
              TR("超链接窗口有页码框（页内跳转用）"));
        check(findDlg->findChild<QLineEdit*>(QStringLiteral("findText")) != nullptr &&
                  findDlg->findChild<QLineEdit*>(QStringLiteral("replaceText")) != nullptr,
              TR("查找替换窗口有查找框和替换框"));
        check(findDlg->findChild<QPushButton*>(QStringLiteral("findPreview")) != nullptr &&
                  findDlg->findChild<QPushButton*>(QStringLiteral("replaceApply")) != nullptr,
              TR("查找替换窗口有「查找」和「替换并另存为」"));
        check(imgReplaceDlg->findChild<QLineEdit*>(QStringLiteral("replaceImage")) != nullptr,
              TR("替换图片窗口有新图片路径框"));
        auto* formTabs = formDlg->findChild<QTabWidget*>(QStringLiteral("formTabs"));
        check(formTabs != nullptr && formTabs->count() == 3,
              TR("表单窗口有三个页签（填写/制作/提取）"));
        check(formDlg->findChild<QTableWidget*>(QStringLiteral("formFillTable")) != nullptr,
              TR("表单填写页有字段表格"));
        check(formDlg->findChild<QListWidget*>(QStringLiteral("formSpecList")) != nullptr,
              TR("表单制作页有字段清单"));
        check(formDlg->findChild<QTableWidget*>(QStringLiteral("formExtractTable")) != nullptr,
              TR("表单提取页有数据表格"));
        // 「框选」按钮要贴着「矩形(pt)」那行，跟批注窗口同一个位置
        check(linkDlg->findChild<QPushButton*>(QStringLiteral("linkPick")) != nullptr,
              TR("超链接窗口「矩形」右边有框选按钮"));
        check(formDlg->findChild<QPushButton*>(QStringLiteral("formPick")) != nullptr,
              TR("表单制作页「矩形」右边有框选按钮"));
        // 预览框选模式可以开也可以关
        check(window.findChild<PdfViewWidget*>() != nullptr, TR("主窗口里有预览控件"));
        {
            auto* v = window.findChild<PdfViewWidget*>();
            if (v != nullptr) {
                check(!v->isSelectMode(), TR("默认不在框选模式（拖框不干扰正常浏览）"));
                v->setSelectMode(true);
                check(v->isSelectMode(), TR("能在预览里打开框选模式"));
                v->setSelectMode(false);
                check(!v->isSelectMode(), TR("框选模式能关掉"));
            }
        }
    }

    // ---- 任务队列带密码：加密 PDF -> docx，验证 password 真透传到 ConvertOptions ----
    // 顺带验证状态栏那枚任务进度：空闲时收起，任务来了才亮，跑完自己收回去
    if (!password.isEmpty()) {
        const std::filesystem::path out(dst.toStdString());
        auto* jobProgress = window.findChild<QWidget*>(QStringLiteral("jobProgress"));
        jobs->enqueue(pw::fsPath(sample.toUtf8().toStdString()), out, "docx", password.toStdString());

        // worker 起来后才会发第一个 Running 通知，最多等 2 秒
        QElapsedTimer settle;
        settle.start();
        bool sawProgress = jobProgress != nullptr && !jobProgress->isHidden();
        while (!sawProgress && settle.hasExpired(2000) == false) {
            QThread::msleep(40);
            QApplication::processEvents();
            sawProgress = jobProgress != nullptr && !jobProgress->isHidden();
        }
        check(sawProgress, TR("有转换任务时状态栏出现进度条（细条 + 百分比）"));
        if (sawProgress) {
            QDir().mkpath(shotDir);
            window.grab().save(shotDir + QStringLiteral("/main-window-progress.png"), "PNG");
        }

        jobs->waitAll();
        settle.restart();
        while (jobProgress != nullptr && !jobProgress->isHidden() && !settle.hasExpired(3000)) {
            QThread::msleep(40);
            QApplication::processEvents();
        }
        check(jobProgress == nullptr || jobProgress->isHidden(),
              TR("任务结束后进度条自动收起（不再留一条空槽 + 0%）"));

        auto snap = jobs->snapshot();
        check(!snap.empty(), TR("任务已入队"));
        if (!snap.empty()) {
            check(snap.back().state == pw::JobState::Done, TR("带密码的转换任务执行完成"));
            check(std::filesystem::exists(out), TR("带密码的转换产物已落盘"));
        }
    }

    // ---- 转换多线程：N 个 pdf->docx 并行真跑，验证线程池上限与全部完成 ----
    if (!sample.isEmpty()) {
        const QString convDir = QDir::temp().filePath(QStringLiteral("jianxpdf-conv-smoke"));
        QDir(convDir).removeRecursively();
        QDir().mkpath(convDir);
        const int n = 6;
        QStringList srcs;
        for (int i = 0; i < n; ++i) {
            const QString copy = convDir + QStringLiteral("/c%1.pdf").arg(i);
            QFile::copy(sample, copy);
            srcs << copy;
        }
        const int cores = QThread::idealThreadCount();
        const int cap = qMax(1, static_cast<int>(cores * 1.3));
        check(jobs->workerLimit() >= 1 && jobs->workerLimit() <= cap,
              TR("转换线程池上限不超过逻辑核数×1.3"));

        // 统计并发峰值：listener 在多个 worker 线程回调，按任务 id 去重计 Running
        std::mutex peakMutex;
        std::set<int> active;
        int peak = 0;
        jobs->setListener([&](const pw::JobInfo& info) {
            std::lock_guard<std::mutex> lk(peakMutex);
            if (info.state == pw::JobState::Running) {
                if (active.insert(info.id).second) {
                    peak = std::max(peak, static_cast<int>(active.size()));
                }
            } else if (info.state == pw::JobState::Done || info.state == pw::JobState::Failed ||
                       info.state == pw::JobState::Cancelled) {
                active.erase(info.id);
            }
        });
        // 只认这一批的 id：队列里还留着前面带密码那次任务，按快照总数数会多算一个
        std::set<int> batchIds;
        for (int i = 0; i < n; ++i) {
            const QString out = convDir + QStringLiteral("/c%1.docx").arg(i);
            batchIds.insert(jobs->enqueue(pw::fsPath(srcs[i].toUtf8().toStdString()),
                                          pw::fsPath(out.toUtf8().toStdString()), "docx"));
        }
        jobs->waitAll();
        jobs->setListener(nullptr);

        auto snap = jobs->snapshot();
        int done = 0;
        int failed = 0;
        int unsettled = 0;
        for (const auto& j : snap) {
            if (batchIds.count(j.id) == 0) continue;
            if (j.state == pw::JobState::Done) ++done;
            else if (j.state == pw::JobState::Failed) ++failed;
            else if (j.state != pw::JobState::Cancelled) ++unsettled;
        }
        std::printf("conv states done=%d failed=%d unsettled=%d\n", done, failed, unsettled);
        check(done == n, TR("6 个并行转换任务全部完成"));
        bool allExist = true;
        for (int i = 0; i < n; ++i) {
            allExist = allExist && QFileInfo::exists(convDir + QStringLiteral("/c%1.docx").arg(i));
        }
        check(allExist, TR("6 个并行转换产物都落盘"));
        std::printf("conv parallel peak=%d cap=%d\n", peak, cap);
        check(peak >= 1 && peak <= cap, TR("并发峰值在线程上限内"));
        check(cap == 1 || peak > 1, TR("多核时转换确实并行（峰值>1）"));
    }

    // ---- 把界面渲染成 PNG：不需要真实屏幕也能看布局 ----
    merge->show();
    extract->show();
    convert->show();
    if (editor) editor->show();
    if (metaDlg) metaDlg->show();
    if (secDlg) secDlg->show();
    if (cmpDlg) cmpDlg->show();
    if (wmDlg) wmDlg->show();
    if (imgDlg) imgDlg->show();
    if (ocrDlg) ocrDlg->show();
    if (annotDlg) annotDlg->show();
    if (linkDlg) linkDlg->show();
    if (findDlg) findDlg->show();
    if (imgReplaceDlg) imgReplaceDlg->show();
    if (formDlg) formDlg->show();

    QTimer::singleShot(1000, &app, [&] {
        std::filesystem::create_directories(shotDir.toStdString());
        const std::filesystem::path dir(shotDir.toStdString());
        auto shoot = [&dir](QWidget* w, const char* name) {
            QPixmap pm = w->grab();
            const auto path = dir / (std::string(name) + ".png");
            const bool ok = pm.save(QString::fromStdString(path.string()), "PNG");
            std::printf("[%s] 截图 %s (%dx%d)\n", ok ? " OK " : "FAIL", path.string().c_str(),
                        pm.width(), pm.height());
            if (!ok) ++failures;
        };
        shoot(&window, "main-window");

        // 「帮助 → 关于」：模态 exec，只能让定时器抓一张再替用户点掉
        {
            std::function<void(int)> closeAbout = [&dir, &closeAbout](int left) {
                QTimer::singleShot(80, [&dir, &closeAbout, left]() {
                    for (QWidget* w : QApplication::topLevelWidgets()) {
                        auto* box = qobject_cast<QMessageBox*>(w);
                        if (box == nullptr || !box->isVisible()) continue;
                        const auto path = dir / "about-dialog.png";
                        box->grab().save(QString::fromStdString(path.string()), "PNG");
                        std::printf("[%s] \u622a\u56fe %s\n", " OK ",
                                    path.string().c_str());
                        box->accept();
                        return;
                    }
                    if (left > 1) closeAbout(left - 1);
                });
            };
            closeAbout(20);
            QMetaObject::invokeMethod(&window, "showAboutDialog");
        }

        // 居中：窗口中心应落在主屏可用区域的中心附近
        if (QScreen* screen = QGuiApplication::primaryScreen()) {
            const QRect avail = screen->availableGeometry();
            const QPoint expect(avail.x() + (avail.width() - window.width()) / 2,
                                avail.y() + (avail.height() - window.height()) / 2);
            const QPoint actual = window.pos();
            const int dx = qAbs(actual.x() - expect.x());
            const int dy = qAbs(actual.y() - expect.y());
            std::printf("       屏幕可用区 %dx%d, 期望 (%d,%d), 实际 (%d,%d)\n", avail.width(),
                        avail.height(), expect.x(), expect.y(), actual.x(), actual.y());
            check(dx <= 12 && dy <= 12, TR("窗口启动位置居中（±12px）"));
        }

        // 用菜单把文件面板切到右侧，验证停靠位置真的变了（两级菜单里的动作，按 objectName 找）
        QAction* toRight = window.findChild<QAction*>(QStringLiteral("dockRightAction"));
        if (toRight != nullptr) {
            toRight->trigger();
            QApplication::processEvents();
            if (dock != nullptr) {
                check(window.dockWidgetArea(dock) == Qt::RightDockWidgetArea,
                      TR("菜单选“靠右”后停靠区变成右侧"));
            }
            shoot(&window, "main-window-right");

            // 再切回左侧，确认两侧都能回去
            QAction* toLeft = window.findChild<QAction*>(QStringLiteral("dockLeftAction"));
            if (toLeft != nullptr) {
                toLeft->trigger();
                QApplication::processEvents();
                if (dock != nullptr) {
                    check(window.dockWidgetArea(dock) == Qt::LeftDockWidgetArea,
                          TR("菜单选“靠左”后停靠区回到左侧"));
                }
            }
        }

        // 日志窗口显隐：隐藏后日志在 splitter 里高度归零、预览区铺满；显示后回来
        auto* logBox = window.findChild<QPlainTextEdit*>(QStringLiteral("logView"));
        auto* logSplitter = window.findChild<QSplitter*>(QStringLiteral("centralSplitter"));
        auto* hideAct = window.findChild<QAction*>(QStringLiteral("logHideAction"));
        auto* showAct = window.findChild<QAction*>(QStringLiteral("logShowAction"));
        check(logBox != nullptr && logSplitter != nullptr && hideAct != nullptr && showAct != nullptr,
              TR("日志窗口是 splitter 的下半区，显隐动作都在"));
        if (logBox != nullptr && logSplitter != nullptr && hideAct != nullptr && showAct != nullptr) {
            check(!logBox->isHidden() && logSplitter->sizes().at(1) > 0, TR("默认显示日志窗口"));
            hideAct->trigger();
            QApplication::processEvents();
            check(logBox->isHidden() && logSplitter->sizes().at(1) == 0,
                  TR("点“隐藏”后日志收起、预览区铺满"));
            check(showAct->isChecked() == false && hideAct->isChecked(), TR("“隐藏”勾选状态跟着切"));
            shoot(&window, "main-window-log-hidden");
            showAct->trigger();
            QApplication::processEvents();
            check(!logBox->isHidden() && logSplitter->sizes().at(1) > 0,
                  TR("点“显示”后日志窗口回到原高度"));
        }

        // 视图-文件列表：显示 / 隐藏两项，隐藏后预览区变宽
        auto* hideFilesAct = window.findChild<QAction*>(QStringLiteral("fileHideAction"));
        auto* showFilesAct = window.findChild<QAction*>(QStringLiteral("fileShowAction"));
        check(hideFilesAct != nullptr && showFilesAct != nullptr,
              TR("视图-文件列表里有“显示文件列表”“隐藏文件列表”"));
        if (dock != nullptr && hideFilesAct != nullptr && showFilesAct != nullptr) {
            hideFilesAct->trigger();
            QApplication::processEvents();
            check(dock->isHidden(), TR("点“隐藏文件列表”后面板收起"));
            showFilesAct->trigger();
            QApplication::processEvents();
            check(!dock->isHidden() && showFilesAct->isChecked(), TR("点“显示文件列表”后面板回来"));
        }

        // 缩放与滚动条：放大后右侧/底部滚动条可拉，缩小后消失，适应宽度贴合视口
        auto* view = window.findChild<PdfViewWidget*>();
        auto* scroll = window.findChild<QScrollArea*>(QStringLiteral("pdfScroll"));
        check(view != nullptr && scroll != nullptr, TR("预览区是 QScrollArea + 可滚动画布"));
        if (view != nullptr && scroll != nullptr && view->document() != nullptr) {
            QScrollBar* vs = scroll->verticalScrollBar();
            QScrollBar* hs = scroll->horizontalScrollBar();

            // 连续滚动：所有页竖着排成一条，拖着滚条/滚轮能一直拉到最后一页
            auto* canvasWidget = window.findChild<QWidget*>(QStringLiteral("pdfCanvas"));
            check(view->pageItemCount() == view->pageCount(),
                  TR("画布把全部页面竖排成一条（页数 = 文档页数）"));
            if (canvasWidget != nullptr) {
                const auto pageItems = canvasWidget->findChildren<QLabel*>(QStringLiteral("pageItem"));
                check(int(pageItems.size()) == view->pageCount(),
                      TR("画布里每一页都有一个页面控件（9 页 = 9 个）"));
                check(canvasWidget->height() > scroll->viewport()->height() || vs->maximum() > 0,
                      TR("整叠页面比视口高，滚动条可以一直往下拉"));
                vs->setValue(vs->maximum());
                QApplication::processEvents();
                check(view->currentPage() == view->pageCount(),
                      TR("滚到最底部时当前页自动变成最后一页"));
                if (int(pageItems.size()) >= 2) {
                    // 停在第一页与第二页的接缝处，截图能看出"页与页是接着的、往下拉就是下一页"
                    const QRect secondInCanvas(
                        QPoint(pageItems.at(1)->mapTo(canvasWidget, QPoint(0, 0))),
                        pageItems.at(1)->size());
                    vs->setValue(qMax(0, secondInCanvas.top() - 60));
                    QApplication::processEvents();
                    shoot(&window, "main-window-scroll");
                }
                vs->setValue(0);
                QApplication::processEvents();
                check(view->currentPage() == 1, TR("滚回最顶部时当前页是第 1 页"));

                // ---- 框选链路：点「框选」→ 窗口先藏起来 → 预览上拖框 → 坐标回填 → 窗口回来 ----
                // 这条链之前只有"开关能切"的断言，用户实际点的时候模态窗口把预览挡住了。
                if (annotDlg != nullptr && !pageItems.isEmpty()) {
                    auto* pickBtn = annotDlg->findChild<QPushButton*>(QStringLiteral("annotPick"));
                    auto* ax0 = annotDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotX0"));
                    check(pickBtn != nullptr && ax0 != nullptr, TR("批注窗口有框选按钮与四个坐标框"));
                    if (pickBtn != nullptr && ax0 != nullptr) {
                        annotDlg->show();
                        QApplication::processEvents();
                        pickBtn->click();
                        QApplication::processEvents();
                        check(!annotDlg->isVisible(),
                              TR("点「在预览里框选」后窗口自动隐藏（模态窗口不再挡住预览）"));
                        check(view->isSelectMode(), TR("点框选后预览进入框选模式"));

                        bool gotSelection = false;
                        int gotPage = 0;
                        QRectF gotRect;
                        QObject::connect(view, &PdfViewWidget::rectSelected, view,
                                         [&](int page, QRectF rect) {
                                             gotSelection = true;
                                             gotPage = page;
                                             gotRect = rect;
                                         });
                        QLabel* page0 = pageItems.first();
                        const QPoint from(40, 50);
                        const QPoint to(220, 200);
                        QMouseEvent press(QEvent::MouseButtonPress, QPointF(from),
                                          page0->mapToGlobal(from), Qt::LeftButton, Qt::LeftButton,
                                          Qt::NoModifier);
                        QApplication::sendEvent(page0, &press);
                        QMouseEvent move(QEvent::MouseMove, QPointF(to), page0->mapToGlobal(to),
                                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
                        QApplication::sendEvent(page0, &move);
                        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(to),
                                            page0->mapToGlobal(to), Qt::LeftButton, Qt::NoButton,
                                            Qt::NoModifier);
                        QApplication::sendEvent(page0, &release);
                        QApplication::processEvents();

                        const double z = view->zoom() > 1e-6 ? view->zoom() : 1.0;
                        check(gotSelection, TR("在预览上按住左键拖一个框，会发出 rectSelected"));
                        if (gotSelection) {
                            check(gotPage == 1 && qAbs(gotRect.width() - 180.0 / z) < 6.0 &&
                                      qAbs(gotRect.height() - 150.0 / z) < 6.0,
                                  TR("框选结果是第 1 页 + 显示空间 pt 矩形（像素 ÷ 缩放）"));
                        }
                        check(annotDlg->isVisible(), TR("拖完框后窗口自己弹回来"));
                        check(ax0->value() > 1.0 && ax0->value() < gotRect.right() + 1.0,
                              TR("框选坐标已回填到批注窗口的 x0 框"));
                        check(!view->isSelectMode(), TR("回填后自动退出框选模式（不会误拖下一页）"));
                    }
                }

                // ---- 文字选中 / 复制：拖出一段字 → Ctrl+C 进剪贴板 ----
                // 页面是位图，选中全靠 core 的逐字版面自己算，所以这里走的是真实鼠标事件链。
                if (!pageItems.isEmpty()) {
                    QLabel* page0 = pageItems.first();
                    const QRect firstChar = view->firstCharRect(1);
                    check(!firstChar.isNull(), TR("第 1 页有文字层（能读出逐字版面）"));

                    const QPoint from(40, 40);
                    const QPoint to(420, 520);
                    QMouseEvent press(QEvent::MouseButtonPress, QPointF(from),
                                      page0->mapToGlobal(from), Qt::LeftButton, Qt::LeftButton,
                                      Qt::NoModifier);
                    QApplication::sendEvent(page0, &press);
                    QMouseEvent move(QEvent::MouseMove, QPointF(to), page0->mapToGlobal(to),
                                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(page0, &move);
                    QApplication::sendEvent(page0, &move);
                    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(to),
                                        page0->mapToGlobal(to), Qt::LeftButton, Qt::NoButton,
                                        Qt::NoModifier);
                    QApplication::sendEvent(page0, &release);
                    QApplication::processEvents();

                    check(view->hasSelection(), TR("在页面上按住左键拖动会选中一段文字"));
                    const QString picked = view->selectedText();
                    check(picked.size() > 20, TR("选中的文字不为空（%1 个字符）").arg(picked.size()));
                    check(picked.contains(QChar('\n')), TR("跨行的选中里带换行（不是一行糊成一条）"));
                    check(!view->isSelectMode() && !view->isInkMode(),
                          TR("选字不会误开框选 / 手绘模式"));

                    // 选中块真的画出来了：在拖过的区域里采样，蓝通道应明显高于红通道
                    // （白纸上盖 27% 的蓝，R≈197 / B≈250；没画出来就是纯白 R=B=255）
                    {
                        const QImage shot = page0->grab().toImage();
                        int bluePixels = 0;
                        for (int y = from.y() + 20; y < to.y() - 20; y += 20) {
                            for (int x = from.x() + 20; x < to.x() - 20; x += 20) {
                                if (x < 0 || y < 0 || x >= shot.width() || y >= shot.height()) continue;
                                const QColor c = shot.pixelColor(x, y);
                                if (c.blue() - c.red() > 10) ++bluePixels;
                            }
                        }
                        check(bluePixels > 20,
                              TR("选中的文字上盖了半透明蓝块（采样命中 %1 处）").arg(bluePixels));
                    }
                    // 有图有真相：选中态截一张，蓝块必须贴在字上
                    shoot(&window, "main-window-text-selection");

                    // 复制：和 Ctrl+C 同一个函数，剪贴板里应该正好是这段文字
                    // （Windows 剪贴板会把 \n 换成 \r\n，比之前先统一成 \n）
                    const int copied = view->copySelection();
                    check(copied == picked.size(),
                          TR("复制返回的字符数和选中的一致（%1）").arg(copied));
                    // 剪贴板是系统级的：别家程序占着的时候 Windows 会让写入失败（读回来是空的）。
                    // 真有内容才比对；空的就是这一轮拿不到剪贴板，不算功能失败。
                    QString clip = QGuiApplication::clipboard()->text();
                    clip.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
                    for (int tries = 0; clip.isEmpty() && tries < 3; ++tries) {
                        QApplication::processEvents();
                        QThread::msleep(60);
                        view->copySelection();
                        clip = QGuiApplication::clipboard()->text();
                        clip.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
                    }
                    if (clip.isEmpty()) {
                        std::printf("NOTE clipboard busy, skip comparing text\n");
                    } else {
                        check(clip == picked, TR("剪贴板里就是预览里选中的那段文字"));
                    }

                    // 悬停到第一个字上：光标要变成 I 形（"能选字"的视觉信号）
                    // 无头环境下光标的更新偶尔会晚一拍，补发两次再判
                    if (!firstChar.isNull()) {
                        const QPointF overText = QPointF(firstChar.center());
                        for (int tries = 0; tries < 3; ++tries) {
                            QMouseEvent hover(QEvent::MouseMove, overText,
                                              page0->mapToGlobal(firstChar.center()), Qt::NoButton,
                                              Qt::NoButton, Qt::NoModifier);
                            QApplication::sendEvent(page0, &hover);
                            QApplication::processEvents();
                            if (page0->cursor().shape() == Qt::IBeamCursor) break;
                        }
                        check(page0->cursor().shape() == Qt::IBeamCursor,
                              TR("鼠标停在文字上时光标变成 I 形"));
                    }

                    // 右键菜单顶部那条「复制所选文字」在有选中时可用
                    bool copyItemSeen = false;
                    bool copyItemEnabled = false;
                    QTimer::singleShot(30, [&] {
                        if (auto* pop = qobject_cast<QMenu*>(QApplication::activePopupWidget())) {
                            const QList<QAction*> acts = pop->actions();
                            if (!acts.isEmpty()) {
                                copyItemSeen = acts.first()->text().contains(TR("复制所选文字"));
                                copyItemEnabled = acts.first()->isEnabled();
                            }
                            pop->close();
                        }
                    });
                    QTimer::singleShot(400, [] {
                        if (auto* pop = QApplication::activePopupWidget()) pop->close();
                    });
                    QMetaObject::invokeMethod(&window, "showPreviewMenu", Qt::DirectConnection,
                                              Q_ARG(int, 1),
                                              Q_ARG(QPoint, page0->mapToGlobal(QPoint(200, 200))));
                    check(copyItemSeen && copyItemEnabled,
                          TR("预览右键菜单顶部有可用的「复制所选文字」"));

                    // 双击选一个词：只有一处、不带换行
                    QMouseEvent dbl(QEvent::MouseButtonDblClick, QPointF(firstChar.center()),
                                    page0->mapToGlobal(firstChar.center()), Qt::LeftButton,
                                    Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(page0, &dbl);
                    QApplication::processEvents();
                    const QString word = view->selectedText();
                    check(view->hasSelection() && !word.isEmpty() && !word.contains(QChar('\n')) &&
                              word.size() < 40,
                          TR("双击选中一个词（%1）").arg(word));

                    // 拖到第 2 页上松手：选中要跨页（两页各自的字都要带出来）
                    if (pageItems.size() >= 2) {
                        QLabel* page1 = pageItems.at(1);
                        const QPoint fromTail(120, 600);
                        const QPoint toHead(260, 80);
                        QMouseEvent ppress(QEvent::MouseButtonPress, QPointF(fromTail),
                                           page0->mapToGlobal(fromTail), Qt::LeftButton,
                                           Qt::LeftButton, Qt::NoModifier);
                        QApplication::sendEvent(page0, &ppress);
                        QMouseEvent pmove(QEvent::MouseMove, QPointF(toHead),
                                          page1->mapToGlobal(toHead), Qt::NoButton, Qt::LeftButton,
                                          Qt::NoModifier);
                        QApplication::sendEvent(page1, &pmove);
                        QMouseEvent prelease(QEvent::MouseButtonRelease, QPointF(toHead),
                                             page1->mapToGlobal(toHead), Qt::LeftButton,
                                             Qt::NoButton, Qt::NoModifier);
                        QApplication::sendEvent(page1, &prelease);
                        QApplication::processEvents();
                        check(view->hasSelection() && view->selectedText().size() > 20,
                              TR("从第 1 页拖到第 2 页能跨页选中（%1 个字符）")
                                  .arg(view->selectedText().size()));
                    }

                    // ---- 双栏页面：右栏也要能选，而且不能把左栏带进来 ----
                    if (!pageItems.isEmpty()) {

                        QLabel* pageR = pageItems.first();
                        auto dragOn = [](QLabel* lbl, const QPoint& a, const QPoint& b) {
                            if (lbl == nullptr) return;
                            QMouseEvent press(QEvent::MouseButtonPress, QPointF(a),
                                              lbl->mapToGlobal(a), Qt::LeftButton, Qt::LeftButton,
                                              Qt::NoModifier);
                            QApplication::sendEvent(lbl, &press);
                            QMouseEvent move(QEvent::MouseMove, QPointF(b), lbl->mapToGlobal(b),
                                             Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
                            QApplication::sendEvent(lbl, &move);
                            QMouseEvent release(QEvent::MouseButtonRelease, QPointF(b),
                                                lbl->mapToGlobal(b), Qt::LeftButton, Qt::NoButton,
                                                Qt::NoModifier);
                            QApplication::sendEvent(lbl, &release);
                            QApplication::processEvents();
                        };
                        dragOn(pageR, QPoint(540, 240), QPoint(760, 420));
                        const QString rightPicked = view->selectedText();
                        check(rightPicked.size() > 20,
                              TR("双栏页在右栏拖也能选中文字（%1 个字符）").arg(rightPicked.size()));
                        bool rightSide = !view->selectionBlocks().isEmpty();
                        for (const PdfViewWidget::SelectionBlock& b : view->selectionBlocks()) {
                            if (b.rect.left() < 300.0) rightSide = false;  // 栏间空白在 300pt 附近
                        }
                        check(rightSide, TR("右栏的选中块不跨到左栏（都在 300 pt 右边）"));
                        check(rightPicked.contains(QStringLiteral("this line")) &&
                                  !rightPicked.contains(QStringLiteral("Broker transactions")),
                              TR("右栏选中的内容就是右栏那段（没带左栏的句子）"));
                        check(!rightPicked.contains(QStringLiteral("Provisions")) &&
                                  !rightPicked.contains(QStringLiteral("Instructions for")),
                              TR("右栏拖选不会把左栏的开头一起选中"));
                        // 有图有真相：双栏页只框右栏，蓝块不该碰左栏
                        shoot(&window, "main-window-two-column-right");
                        std::printf("DEBUG right picked = [%s]\n",
                                    rightPicked.left(60).toUtf8().constData());
                    }

                    // ---- 选中文字后右键直接批注 / 改字：不用再拖一次框 ----
                    // 走的是"菜单点了动作 → startInlineEdit 发现已有选区 → 直接写"的真实链路
                    {
                        // 一段"按住左键拖过去"的鼠标事件链，后面几条用例共用
                        auto dragSelect = [](QLabel* lbl, const QPoint& from, const QPoint& to) {
                            if (lbl == nullptr) return;
                            QMouseEvent press(QEvent::MouseButtonPress, QPointF(from),
                                              lbl->mapToGlobal(from), Qt::LeftButton,
                                              Qt::LeftButton, Qt::NoModifier);
                            QApplication::sendEvent(lbl, &press);
                            QMouseEvent move(QEvent::MouseMove, QPointF(to), lbl->mapToGlobal(to),
                                             Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
                            QApplication::sendEvent(lbl, &move);
                            QMouseEvent release(QEvent::MouseButtonRelease, QPointF(to),
                                                lbl->mapToGlobal(to), Qt::LeftButton, Qt::NoButton,
                                                Qt::NoModifier);
                            QApplication::sendEvent(lbl, &release);
                            QApplication::processEvents();
                        };

                        QLabel* pageH = pageItems.first();
                        const QPoint hFrom(60, 90);
                        const QPoint hTo(430, 250);
                        dragSelect(pageH, hFrom, hTo);

                        const QVector<PdfViewWidget::SelectionBlock> blocks = view->selectionBlocks();
                        check(!blocks.isEmpty() && blocks.first().page == 1,
                              TR("选区按行拆成块（%1 块，都在第 1 页）").arg(blocks.size()));
                        bool inside = !blocks.isEmpty();
                        for (const PdfViewWidget::SelectionBlock& b : blocks) {
                            if (b.page != 1 || b.rect.left() < -1.0 || b.rect.top() < -1.0 ||
                                b.rect.right() > 600.0 || b.rect.bottom() > 800.0) {
                                inside = false;
                            }
                        }
                        check(inside, TR("选区块的坐标落在页面范围内（显示空间 pt，能直接当批注框）"));
                        {
                            double b = -1e9;
                            for (const PdfViewWidget::SelectionBlock& blk : blocks) {
                                b = qMax(b, blk.rect.bottom());
                            }
                            // 这是双栏页：拖选范围只到第 2 段中间，就不该把两栏整页都圈进来
                            // （按整页纵向找最近行会跳到右栏同高的行，选中范围一路拉到页尾）
                            const int pickedChars = view->selectedText().size();
                            check(pickedChars < 900,
                                  TR("双栏页上拖一小段，不会把整页都选中（%1 个字符）").arg(pickedChars));
                            check(b < 300.0, TR("选区块停在拖到的那一行附近（底部 %1 pt）")
                                                 .arg(b, 0, 'f', 1));
                        }

                        // 有选中时，菜单里那几个"落在文字上"的动作换成"所选文字"
                        bool hlSeen = false;
                        bool hlEnabled = false;
                        bool replaceSeen = false;
                        QTimer::singleShot(30, [&] {
                            if (auto* pop = qobject_cast<QMenu*>(QApplication::activePopupWidget())) {
                                for (QAction* a : pop->actions()) {
                                    if (a->text() == TR("高亮所选文字")) {
                                        hlSeen = true;
                                        hlEnabled = a->isEnabled();
                                    }
                                    if (a->text() == TR("改这里的文字…（用选中范围）")) replaceSeen = true;
                                }
                                pop->close();
                            }
                        });
                        QTimer::singleShot(400, [] {
                            if (auto* pop = QApplication::activePopupWidget()) pop->close();
                        });
                        QMetaObject::invokeMethod(&window, "showPreviewMenu", Qt::DirectConnection,
                                                  Q_ARG(int, 1),
                                                  Q_ARG(QPoint, pageH->mapToGlobal(QPoint(200, 200))));
                        check(hlSeen && hlEnabled && replaceSeen,
                              TR("有选中时右键菜单变成「高亮所选文字」「改这里的文字…（用选中范围）」"));

                        // 真跑一次高亮：选了几行就写几条，落到 _已编辑.pdf
                        const QString base = view->currentPath();
                        const QFileInfo baseInfo(base);
                        const QString derived =
                            baseInfo.absolutePath() + QLatin1Char('/') + baseInfo.completeBaseName() +
                            TR("_已编辑.pdf");
                        QMetaObject::invokeMethod(&window, "startInlineEdit", Qt::DirectConnection,
                                                  Q_ARG(int, 1));
                        QApplication::processEvents();
                        check(QFileInfo::exists(derived),
                              TR("选中文字后点高亮，直接出了 %1").arg(QFileInfo(derived).fileName()));
                        auto listed = converter->pdfBackend()->listAnnotations(
                            pw::fsPath(derived.toUtf8().toStdString()), 0);
                        check(listed.ok() && int(listed.value().size()) == blocks.size(),
                              TR("高亮真的写成了批注（%1 条）").arg(
                                  listed.ok() ? int(listed.value().size()) : -1));
                        check(view->currentPath() == derived, TR("写完预览自动切到产物"));
                        // 有图有真相：批注层是否贴着每一行（重载后的预览就是产物文件）
                        shoot(&window, "main-window-selection-highlight");

                        // 恢复成样本，再试「删掉这里的文字（用选中范围）」——这条不弹输入框
                        QString reopenErr;
                        check(view->openDocument(sample, &reopenErr),
                              TR("把预览恢复到样本，继续测删除"));
                        QApplication::processEvents();
                        {
                            dragSelect(view->pageLabelAt(1), QPoint(60, 90), QPoint(430, 250));
                            QMetaObject::invokeMethod(&window, "startInlineEdit",
                                                      Qt::DirectConnection, Q_ARG(int, 10));
                            QApplication::processEvents();
                            auto* logBox2 = window.findChild<QPlainTextEdit*>();
                            check(logBox2 != nullptr && logBox2->toPlainText().contains(
                                                            TR("删掉这里的文字")),
                                  TR("选一段字点「删掉这里的文字」，日志记下这次改动"));
                        }

                        // 下划线 / 删除线 / 波浪线：同一条链路，只是批注类型不同
                        const QVector<QPair<int, int>> lineKinds = {
                            {2, static_cast<int>(pw::AnnotKind::Underline)},
                            {3, static_cast<int>(pw::AnnotKind::StrikeOut)},
                            {4, static_cast<int>(pw::AnnotKind::Squiggly)},
                        };
                        for (const QPair<int, int>& one : lineKinds) {
                            view->openDocument(sample, &reopenErr);
                            QApplication::processEvents();
                            dragSelect(view->pageLabelAt(1), QPoint(60, 90), QPoint(430, 250));
                            const int wantBlocks = view->selectionBlocks().size();
                            QMetaObject::invokeMethod(&window, "startInlineEdit",
                                                      Qt::DirectConnection,
                                                      Q_ARG(int, one.first));
                            QApplication::processEvents();
                            auto marks = converter->pdfBackend()->listAnnotations(
                                pw::fsPath(derived.toUtf8().toStdString()), 0);
                            bool kindOk = marks.ok() && int(marks.value().size()) == wantBlocks;
                            if (kindOk) {
                                for (const pw::AnnotInfo& info : marks.value()) {
                                    if (static_cast<int>(info.kind) != one.second) kindOk = false;
                                }
                            }
                            check(kindOk, TR("动作 %1 按选区写出 %2 条批注，类型也对")
                                              .arg(one.first)
                                              .arg(wantBlocks));
                        }

                        // 改字：选区原文直接当"原文"，按选中范围的外接矩形写回
                        view->openDocument(sample, &reopenErr);
                        QApplication::processEvents();
                        dragSelect(view->pageLabelAt(1), QPoint(60, 90), QPoint(430, 250));
                        const QString pickedBefore = view->selectedText();
                        window.previewInlineEditForTest(9, 1, QRectF(), TR("已被改写的一段"));
                        QApplication::processEvents();
                        check(!pickedBefore.isEmpty() && view->currentPath() == derived,
                              TR("选一段字点「改这里的文字」，按选区写回并切到产物"));
                        {
                            auto reopened = converter->pdfBackend()->open(
                                pw::fsPath(derived.toUtf8().toStdString()));
                            std::string wroteText;
                            if (reopened.ok()) {
                                auto got = reopened.value()->pageText(0, &wroteText);
                                if (!got.ok()) wroteText.clear();
                            }
                            check(wroteText.find("已被改写的一段") != std::string::npos,
                                  TR("产物里能读到新写的文字（选区那段被替换）"));
                        }

                        // ---- 右键「字体」：加粗 / 斜体 / 字体颜色 / 字体大小 ----
                        {
                            view->openDocument(sample, &reopenErr);
                            QApplication::processEvents();
                            dragSelect(view->pageLabelAt(1), hFrom, hTo);

                            // 菜单结构：字体子菜单里四项齐全，颜色和字号各自还带子菜单
                            bool fontSeen = false, fontEnabled = false, fourItems = false;
                            bool colorAuto = false, colorMore = false;
                            bool sizeWord = false, sizeCustom = false;
                            QTimer::singleShot(30, [&] {
                                auto* pop =
                                    qobject_cast<QMenu*>(QApplication::activePopupWidget());
                                if (pop == nullptr) return;
                                for (QAction* a : pop->actions()) {
                                    if (a->text() != TR("字体")) continue;
                                    fontSeen = true;
                                    fontEnabled = a->isEnabled();
                                    QMenu* fm = a->menu();
                                    if (fm == nullptr) break;
                                    QMenu* colorMenu = nullptr;
                                    QMenu* sizeMenu = nullptr;
                                    bool bold = false, italic = false;
                                    for (QAction* f : fm->actions()) {
                                        const QString d = f->data().toString();
                                        if (d == QLatin1String("font:bold")) bold = true;
                                        if (d == QLatin1String("font:italic")) italic = true;
                                        if (f->text() == TR("字体颜色")) colorMenu = f->menu();
                                        if (f->text() == TR("字体大小")) sizeMenu = f->menu();
                                    }
                                    fourItems = bold && italic && colorMenu && sizeMenu;
                                    if (colorMenu != nullptr) {
                                        for (QAction* c : colorMenu->actions()) {
                                            if (c->text() == TR("自动（黑）")) colorAuto = true;
                                            if (c->text() == TR("更多颜色…")) colorMore = true;
                                        }
                                    }
                                    if (sizeMenu != nullptr) {
                                        for (QAction* s : sizeMenu->actions()) {
                                            if (s->data().toString() ==
                                                QLatin1String("font:size:10.5")) {
                                                sizeWord = true;
                                            }
                                            if (s->data().toString() ==
                                                QLatin1String("font:size:custom")) {
                                                sizeCustom = true;
                                            }
                                        }
                                    }
                                    // 顺手抓一张"字体展开后"的菜单图：把子菜单弹在右边再拍
                                    fm->popup(pop->mapToGlobal(QPoint(pop->width() - 4, 60)));
                                    QApplication::processEvents();
                                    shoot(fm, "preview-menu-font");
                                    fm->close();
                                    if (colorMenu != nullptr) {
                                        colorMenu->popup(
                                            pop->mapToGlobal(QPoint(pop->width() - 4, 120)));
                                        QApplication::processEvents();
                                        shoot(colorMenu, "preview-menu-font-color");
                                        colorMenu->close();
                                    }
                                }
                                pop->close();
                            });
                            QTimer::singleShot(400, [] {
                                if (auto* pop = QApplication::activePopupWidget()) pop->close();
                            });
                            QMetaObject::invokeMethod(&window, "showPreviewMenu",
                                                      Qt::DirectConnection, Q_ARG(int, 1),
                                                      Q_ARG(QPoint, view->pageLabelAt(1)
                                                                         ->mapToGlobal(QPoint(200, 200))));
                            check(fontSeen && fontEnabled && fourItems,
                                  TR("右键有可用的「字体」子菜单：加粗 / 斜体 / 字体颜色 / 字体大小"));
                            check(colorAuto && colorMore,
                                  TR("字体颜色面板里有「自动（黑）」和「更多颜色…」"));
                            check(sizeWord && sizeCustom,
                                  TR("字体大小是 Word 字号表（含五号 10.5，另有「其它字号…」）"));

                            // 真改一遍：加粗 → 斜体（连着点，第二次必须从原稿重写，不能叠字）
                            auto countOf = [](const std::string& hay, const std::string& needle) {
                                int n = 0;
                                if (needle.empty()) return n;
                                for (size_t at = hay.find(needle); at != std::string::npos;
                                     at = hay.find(needle, at + needle.size())) {
                                    ++n;
                                }
                                return n;
                            };
                            auto readBytes = [](const QString& path) {
                                QFile f(path);
                                std::string out;
                                if (f.open(QIODevice::ReadOnly)) out = f.readAll().toStdString();
                                return out;
                            };
                            auto pageOneText = [&](const QString& path) {
                                std::string got;
                                auto doc = converter->pdfBackend()->open(
                                    pw::fsPath(path.toUtf8().toStdString()));
                                if (doc.ok()) {
                                    std::string body;
                                    if (doc.value()->pageText(0, &body).ok()) got = body;
                                }
                                return got;
                            };

                            // 从选中行里挑一个"在整页原文里只出现一次"的词，用它数重排次数：
                            // 重排一次后这句会变成两份（白底盖住的原文仍在页面里，pageText 两份都能读到）；
                            // 第二次如果还从原稿写，就还是两份，叠着写就会变三份。
                            const std::string pageBase = pageOneText(sample);
                            std::string needle;
                            for (const PdfViewWidget::SelectionBlock& b : view->selectionBlocks()) {
                                const QStringList words = b.text.split(QLatin1Char(' '),
                                                                       Qt::SkipEmptyParts);
                                for (const QString& w : words) {
                                    QString clean;
                                    for (const QChar ch : w) {
                                        if (ch.isLetter()) clean += ch;
                                    }
                                    if (clean.size() < 6) continue;
                                    const std::string one = clean.toUtf8().toStdString();
                                    if (countOf(pageBase, one) == 1) {
                                        needle = one;
                                        break;
                                    }
                                }
                                if (!needle.empty()) break;
                            }
                            const int hitsBase = countOf(pageBase, needle);

                            auto click = [&](const char* data) {
                                QAction act;
                                act.setData(QString::fromLatin1(data));
                                QMetaObject::invokeMethod(&window, "setSelectionFontFromMenu",
                                                          Qt::DirectConnection,
                                                          Q_ARG(QAction*, &act));
                                QApplication::processEvents();
                            };

                            click("font:bold");
                            const std::string boldBytes = readBytes(derived);
                            check(QFileInfo::exists(derived) &&
                                      boldBytes.find("Helvetica-Bold") != std::string::npos,
                                  TR("加粗写进去了：产物里用的是 Helvetica-Bold"));
                            const int hitsBold = countOf(pageOneText(derived), needle);
                            check(hitsBase > 0 && hitsBold == hitsBase * 2,
                                  TR("加粗是重排这一行（原文 %1 处 → 产物 %2 处）")
                                      .arg(hitsBase)
                                      .arg(hitsBold));

                            click("font:italic");
                            const std::string biBytes = readBytes(derived);
                            check(biBytes.find("Helvetica-BoldOblique") != std::string::npos,
                                  TR("再点斜体变成 Helvetica-BoldOblique（粗斜都留着）"));
                            const int hitsTwo = countOf(pageOneText(derived), needle);
                            check(hitsTwo == hitsBold,
                                  TR("连改两次不会叠成三份（还是 %1 处）").arg(hitsTwo));

                            // 颜色：点红 → 预览里那段应该能采到红字
                            click("font:color:#C00000");
                            QApplication::processEvents();
                            QImage pageShot;
                            if (QLabel* lbl = view->pageLabelAt(1)) pageShot = lbl->grab().toImage();
                            int redPixels = 0;
                            for (int y = 0; y < pageShot.height(); ++y) {
                                for (int x = 0; x < pageShot.width(); ++x) {
                                    const QColor c = pageShot.pixelColor(x, y);
                                    if (c.red() > 120 && c.green() < 80 && c.blue() < 80) ++redPixels;
                                }
                            }
                            check(redPixels > 200,
                                  TR("换成红色后预览里能看到红字（%1 个像素）").arg(redPixels));
                            shoot(&window, "main-window-font-red-italic");

                            // 「更多颜色…」：真的把取色面板弹出来，定时器替你点确定。
                            // （原生取色器在"右键菜单刚关掉"的窗口上会被立刻取消，
                            //   这里断言弹出来的确实是 Qt 自己的面板，并且颜色真的写进去了）
                            bool dialogSeen = false;
                            bool dialogIsQtPanel = false;
                            QTimer::singleShot(80, [&] {
                                for (QWidget* w : QApplication::topLevelWidgets()) {
                                    auto* dlg = qobject_cast<QColorDialog*>(w);
                                    if (dlg == nullptr || !dlg->isVisible()) continue;
                                    dialogSeen = true;
                                    dialogIsQtPanel = true;
                                    dlg->setCurrentColor(QColor(QStringLiteral("#123456")));
                                    dlg->accept();
                                }
                            });
                            QAction customAct;
                            customAct.setData(QStringLiteral("font:color:custom"));
                            QMetaObject::invokeMethod(&window, "setSelectionFontFromMenu",
                                                      Qt::DirectConnection,
                                                      Q_ARG(QAction*, &customAct));
                            QApplication::processEvents();
                            check(dialogSeen && dialogIsQtPanel,
                                  TR("「更多颜色…」弹的是 Qt 自己的取色面板（能在任何窗口激活状态下点确定）"));
                            auto* logCustom = window.findChild<QPlainTextEdit*>();
                            check(logCustom != nullptr &&
                                      logCustom->toPlainText().contains(
                                          TR("颜色 #123456")),
                                  TR("面板里挑的颜色点确定后真的写进去了（#123456）"));

                            // 字号：五号 -> 16 磅，日志里要能看出是 16 磅，选区还在（可以接着调）
                            click("font:size:16");
                            auto* logBox = window.findChild<QPlainTextEdit*>();
                            check(logBox != nullptr &&
                                      logBox->toPlainText().contains(TR("16 磅")),
                                  TR("字号改成 16 磅，日志记下这次改动"));
                            check(view->hasSelection(),
                                  TR("改完字体选区还在，可以接着调下一项"));

                            // 再来一张"整段"的：选完整一段不会只盖住半行，效果更好看
                            // （缩到 100% 再截，页面能整幅放进预览，不然左右两边会被视口切掉）
                            view->openDocument(sample, &reopenErr);
                            QApplication::processEvents();
                            view->setZoom(1.0);
                            QApplication::processEvents();
                            dragSelect(view->pageLabelAt(1), QPoint(45, 265), QPoint(300, 340));
                            click("font:bold");
                            click("font:color:#C00000");
                            // 截图前把选区清掉，红字本身看得更清楚（蓝块会盖在字上）
                            view->clearSelection();
                            QApplication::processEvents();
                            shoot(&window, "main-window-font-paragraph");
                            view->setZoom(1.5);
                            QApplication::processEvents();
                        }

                        // 收尾：预览回到样本，列表里去掉这次顺手生成的产物
                        view->openDocument(sample, &reopenErr);
                        QApplication::processEvents();
                        if (auto* list = window.findChild<QListWidget*>()) {
                            for (int i = list->count() - 1; i >= 0; --i) {
                                if (list->item(i)->data(Qt::UserRole).toString() == derived) {
                                    delete list->item(i);
                                }
                            }
                        }
                    }

                    view->clearSelection();
                    check(!view->hasSelection(), TR("Esc / 清除后不再有选中"));
                }

                // ---- 窗口是非模态的：弹着的时候主窗口和预览都还能用 ----
                // 之前这些窗口走 exec()，模态把主窗口和预览一起框死，框选点了也没反应。
                if (annotDlg != nullptr) {
                    annotDlg->show();
                    QApplication::processEvents();
                    check(!annotDlg->isModal() && QApplication::activeModalWidget() == nullptr &&
                              window.isEnabled(),
                          TR("编辑窗口是非模态的（弹着时没有模态窗口在挡，主窗口仍可用）"));
                    annotDlg->hide();
                }

                // ---- 从菜单真点一次「注释批注」：真实入口开出来的窗口必须是非模态的 ----
                // 上面测的是冒烟自己 new 的例子；这里走 MainWindow 的槽 + presentEditDialog，
                // 和用户点菜单完全同一条路径。
                {
                    QAction* annotAct = nullptr;
                    for (auto* act : window.menuBar()->findChildren<QAction*>()) {
                        if (act->text().contains(TR("注释批注…"))) {
                            annotAct = act;
                            break;
                        }
                    }
                    check(annotAct != nullptr, TR("菜单里有「注释批注」这一项"));
                    if (annotAct != nullptr) {
                        annotAct->trigger();
                        QApplication::processEvents();
                        auto* opened = window.findChild<AnnotDialog*>();
                        check(opened != nullptr && opened->isVisible(),
                              TR("点菜单后批注窗口直接显示出来"));
                        check(opened != nullptr && !opened->isModal() &&
                                  QApplication::activeModalWidget() == nullptr && window.isEnabled(),
                              TR("菜单开出来的批注窗口是非模态的（主窗口没被禁用、没有模态窗口在挡）"));
                        if (opened != nullptr) opened->close();
                        QApplication::processEvents();
                    }
                }
                // ---- 连续加批注 + Ctrl+S 统一保存：真的走一遍主窗口的草稿流程 ----
                {
                    const QString copy = QDir(dst).filePath(QStringLiteral("save-flow.pdf"));
                    QFile::remove(copy);
                    check(QFile::copy(QFileInfo(sample).absoluteFilePath(), copy),
                          TR("复制样本用于保存流程测试"));
                    window.openFilesFromCommandLine(QStringList{copy});
                    QApplication::processEvents();
                    // 命令行入口只预览列表里第一个 PDF（样本），这里手动选中副本再切过去
                    QListWidget* list = nullptr;
                    for (auto* candidate : window.findChildren<QListWidget*>()) {
                        if (candidate->count() > 0) {
                            list = candidate;
                            break;
                        }
                    }
                    if (list != nullptr) {
                        for (int i = 0; i < list->count(); ++i) {
                            if (QFileInfo(list->item(i)->data(Qt::UserRole).toString())
                                    .absoluteFilePath() == QFileInfo(copy).absoluteFilePath()) {
                                list->setCurrentRow(i);
                                break;
                            }
                        }
                        QMetaObject::invokeMethod(&window, "previewSelected");
                        QApplication::processEvents();
                    }
                    auto* v = window.findChild<PdfViewWidget*>();
                    check(v != nullptr && QFileInfo(v->currentPath()).absoluteFilePath() ==
                                              QFileInfo(copy).absoluteFilePath(),
                          TR("保存流程：预览已切到副本文件"));

                    QAction* annotAct = nullptr;
                    for (auto* act : window.menuBar()->findChildren<QAction*>()) {
                        if (act->text().contains(TR("注释批注…"))) {
                            annotAct = act;
                            break;
                        }
                    }
                    if (annotAct != nullptr) {
                        annotAct->trigger();
                        QApplication::processEvents();
                    }
                    AnnotDialog* draftDlg = nullptr;
                    for (auto* candidate : window.findChildren<AnnotDialog*>()) {
                        if (candidate->isVisible()) draftDlg = candidate;
                    }
                    check(draftDlg != nullptr, TR("保存流程：批注窗口已打开"));
                    if (draftDlg != nullptr) {
                        auto* kind = draftDlg->findChild<QComboBox*>(QStringLiteral("annotKind"));
                        const int squareIndex = kind != nullptr ? kind->findText(TR("矩形")) : -1;
                        if (kind != nullptr && squareIndex >= 0) kind->setCurrentIndex(squareIndex);
                        auto* x0 = draftDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotX0"));
                        auto* y0 = draftDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotY0"));
                        auto* x1 = draftDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotX1"));
                        auto* y1 = draftDlg->findChild<QDoubleSpinBox*>(QStringLiteral("annotY1"));
                        if (x0) x0->setValue(60.0);
                        if (y0) y0->setValue(80.0);
                        if (x1) x1->setValue(200.0);
                        if (y1) y1->setValue(150.0);
                        auto* apply = draftDlg->findChild<QPushButton*>(QStringLiteral("annotApply"));
                        if (apply != nullptr) {
                            apply->click();
                            QApplication::processEvents();
                        }
                        check(v != nullptr && QFileInfo(v->currentPath()).absoluteFilePath() !=
                                                  QFileInfo(copy).absoluteFilePath(),
                              TR("加完批注先落在草稿里（预览已经不是原文件）"));

                        QAction* saveAct = nullptr;
                        for (auto* act : window.menuBar()->findChildren<QAction*>()) {
                            if (act->text() == TR("保存")) {
                                saveAct = act;
                                break;
                            }
                        }
                        check(saveAct != nullptr && saveAct->shortcut() == QKeySequence::Save,
                              TR("文件菜单有「保存」，快捷键 Ctrl+S"));
                        if (saveAct != nullptr) {
                            saveAct->trigger();
                            QApplication::processEvents();
                        }
                        auto listed = converter->pdfBackend()->listAnnotations(
                            pw::fsPath(copy.toUtf8().toStdString()));
                        check(listed.ok() && listed.value().size() == 1,
                              TR("Ctrl+S 把草稿里的批注写回了原文件"));
                        check(v != nullptr && QFileInfo(v->currentPath()).absoluteFilePath() ==
                                                  QFileInfo(copy).absoluteFilePath(),
                              TR("保存后预览回到原文件（不再停在临时草稿）"));
                        draftDlg->close();
                        QApplication::processEvents();
                    }
                    // 这段测试换了文档，把预览切回样本，别影响后面的缩放/适应窗口用例
                    if (list != nullptr) {
                        for (int i = 0; i < list->count(); ++i) {
                            if (QFileInfo(list->item(i)->data(Qt::UserRole).toString())
                                    .absoluteFilePath() ==
                                QFileInfo(sample).absoluteFilePath()) {
                                list->setCurrentRow(i);
                                break;
                            }
                        }
                        QMetaObject::invokeMethod(&window, "previewSelected");
                        QApplication::processEvents();
                        // 换文档会重建页面控件：把待删除的旧 label 清掉，后面按名字查不会拿到旧的
                        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                        QApplication::processEvents();
                    }
                    QFile::remove(copy);
                }
            }

            view->setZoom(3.0);
            QApplication::processEvents();
            check(vs->maximum() > 0 && hs->maximum() > 0,
                  TR("放大到 300% 后右侧/底部都出现可拉动的滚动条"));
            vs->setValue(vs->maximum() / 2);
            check(vs->value() > 0 && vs->value() <= vs->maximum(),
                  TR("竖直滚动条能拖到页面中部"));
            shoot(&window, "main-window-zoom");
            view->setZoom(0.5);
            QApplication::processEvents();
            check(hs->maximum() == 0, TR("缩小到 50% 后横向不再需要滚动、整页宽度装得下"));
            view->fitWidth();
            QApplication::processEvents();
            check(hs->maximum() == 0 && scroll->widget()->width() <= scroll->viewport()->width() + 2,
                  TR("“适应宽度”后横向不再需要滚动、页面铺满视口"));
            view->fitPage();
            QApplication::processEvents();
            const auto fittedPages =
                canvasWidget->findChildren<QLabel*>(QStringLiteral("pageItem"));
            check(hs->maximum() == 0 && !fittedPages.isEmpty() &&
                      fittedPages.first()->height() <= scroll->viewport()->height(),
                  TR("“适应窗口”后横向不滚、单页整页高度装进视口（后续页继续往下滚）"));
            const double beforeWheel = view->zoom();
            QWheelEvent wheel(QPointF(20, 20), QPointF(20, 20), QPoint(), QPoint(0, 120),
                              Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
            QApplication::sendEvent(scroll->viewport(), &wheel);
            QApplication::processEvents();
            check(view->zoom() > beforeWheel, TR("Ctrl + 滚轮在预览区里放大一档"));

            // ---- 页面版式：单页 / 双页 / 四页（一屏显示几页、怎么摆）----
            {
                auto* layoutBtn = window.findChild<QToolButton*>(QStringLiteral("layoutModeButton"));
                check(layoutBtn != nullptr && layoutBtn->menu() != nullptr &&
                          layoutBtn->menu()->actions().size() == 3,
                      TR("导航条上有版式按钮，点开是单页/双页/四页三项"));
                auto* actSingle = window.findChild<QAction*>(QStringLiteral("layoutSingleAction"));
                auto* actDuo = window.findChild<QAction*>(QStringLiteral("layoutDuoAction"));
                auto* actQuad = window.findChild<QAction*>(QStringLiteral("layoutQuadAction"));
                auto* menuLayout = window.findChild<QMenu*>(QStringLiteral("menuPageLayout"));
                check(menuLayout != nullptr && actSingle != nullptr && actDuo != nullptr &&
                          actQuad != nullptr,
                      TR("视图-页面布局里有单页/双页/四页三项"));
                check(view->layoutMode() == PdfViewWidget::LayoutMode::Single && actSingle->isChecked(),
                      TR("默认版式是单页"));

                const double zoomBeforeLayout = view->zoom();
                auto rectOf = [&](int i) {
                    const auto items =
                        canvasWidget->findChildren<QLabel*>(QStringLiteral("pageItem"));
                    return QRect(QPoint(items.at(i)->mapTo(canvasWidget, QPoint(0, 0))),
                                 items.at(i)->size());
                };
                auto itemCount = [&] {
                    return canvasWidget->findChildren<QLabel*>(QStringLiteral("pageItem")).size();
                };
                // 页 label 是自己 setGeometry 摆的（不走布局）：布局会顺带 show() 新 child，
                // 手工摆位时必须自己 show。漏掉的话画布只有一片灰，可几何断言照样全绿
                //（隐藏件也有 geometry），所以这里必须断言"真的可见 + 真的画出了位图"。
                auto pagesShownOnScreen = [&] {
                    const auto items =
                        canvasWidget->findChildren<QLabel*>(QStringLiteral("pageItem"));
                    if (items.isEmpty()) return false;
                    bool anyPixmap = false;
                    for (const QLabel* item : items) {
                        if (!item->isVisible()) return false;
                        // Qt6 的 pixmap() 返回值不是指针
                        if (!item->pixmap().isNull()) anyPixmap = true;
                    }
                    return anyPixmap;
                };
                check(pagesShownOnScreen(),
                      TR("页在画布上是可见的，且视口附近的页渲染出了位图"));

                // 双页：第 1、2 页并排在同一行，这一屏缩放到装进视口
                view->setLayoutMode(PdfViewWidget::LayoutMode::Duo);
                QApplication::processEvents();
                check(view->layoutMode() == PdfViewWidget::LayoutMode::Duo,
                      TR("能切到双页版式"));
                check(actDuo->isChecked() && !actSingle->isChecked(),
                      TR("从预览切版式后，视图菜单的勾选跟着走"));
                if (itemCount() >= 2) {
                    const QRect r0 = rectOf(0);
                    const QRect r1 = rectOf(1);
                    check(qAbs(r0.top() - r1.top()) <= 2 && r1.left() >= r0.right() - 1,
                          TR("双页版式下第 1、2 页并排在同一行"));
                    check(r0.height() <= scroll->viewport()->height() + 4,
                          TR("双页版式把这一屏（两页）缩放到装进视口"));
                    check(pagesShownOnScreen(), TR("切到双页后页依然可见并渲染"));
                    shoot(&window, "main-window-layout-duo");
                }
                view->showPage(4);
                QApplication::processEvents();
                check(view->currentPage() == 4,
                      TR("双页版式跳到第 4 页后，当前页保持是 4"));

                // 四页：2×2 一组，组间缝比屏内页缝宽，一屏装下四页
                view->setLayoutMode(PdfViewWidget::LayoutMode::Quad);
                QApplication::processEvents();
                check(view->layoutMode() == PdfViewWidget::LayoutMode::Quad,
                      TR("能切到四页版式"));
                check(actQuad->isChecked(), TR("切到四页后菜单勾选跟着走"));
                if (itemCount() >= 4) {
                    const QRect r0 = rectOf(0);
                    const QRect r1 = rectOf(1);
                    const QRect r2 = rectOf(2);
                    const QRect r3 = rectOf(3);
                    check(qAbs(r0.top() - r1.top()) <= 2 && r1.left() >= r0.right() - 1,
                          TR("四页版式第 1、2 页在第一行并排"));
                    check(qAbs(r2.left() - r0.left()) <= 2 && r2.top() >= r0.bottom() - 1,
                          TR("四页版式第 3 页在第 1 页正下方（2×2）"));
                    check(qAbs(r3.left() - r1.left()) <= 2 && r3.top() >= r1.bottom() - 1,
                          TR("四页版式第 4 页在第 2 页正下方"));
                    check(r3.bottom() <= scroll->viewport()->height() + 4,
                          TR("四页版式把 2×2 这一屏缩放到装进视口"));
                    check(pagesShownOnScreen(), TR("切到四页后页依然可见并渲染"));
                    if (itemCount() >= 5) {
                        const QRect r4 = rectOf(4);
                        check(r4.top() - r3.bottom() > r2.top() - r1.bottom(),
                              TR("四页版式的组间缝比屏内页缝宽（2×2 成组）"));
                    }
                    shoot(&window, "main-window-layout-quad");
                }
                check(view->currentPage() == 4,
                      TR("切到四页版式后当前页还是用户在看的那一页"));

                view->showPage(6);
                QApplication::processEvents();
                check(view->currentPage() == 6,
                      TR("四页版式跳到第 6 页（第二屏）后当前页是 6"));

                // 菜单项点回单页：页重新竖排成一列，并把缩放恢复，别影响后面的用例
                actSingle->trigger();
                QApplication::processEvents();
                check(view->layoutMode() == PdfViewWidget::LayoutMode::Single &&
                          actSingle->isChecked(),
                      TR("菜单里点「单页」能切回单页版式"));
                if (itemCount() >= 2) {
                    const QRect r0 = rectOf(0);
                    const QRect r1 = rectOf(1);
                    check(qAbs(r1.left() - r0.left()) <= 2 && r1.top() >= r0.bottom() - 1,
                          TR("切回单页后第 2 页在第 1 页正下方（竖排一列）"));
                    check(pagesShownOnScreen(), TR("切回单页后页依然可见并渲染"));
                }
                view->setZoom(zoomBeforeLayout);
                QApplication::processEvents();
            }

            // 导航条挂在状态栏上：和右下角任务进度同一行，预览区不再被占一行
            auto* pageNav = window.findChild<QWidget*>(QStringLiteral("pageNav"));
            auto* pageSpin = window.findChild<QSpinBox*>(QStringLiteral("pageSpin"));
            check(pageNav != nullptr && pageSpin != nullptr,
                  TR("导航条带上一页/下一页/放大/缩小/页码输入"));
            if (pageNav != nullptr && pageSpin != nullptr) {
                auto* progressHost = window.findChild<QWidget*>(QStringLiteral("jobProgress"));
                auto* progressBar = window.findChild<QProgressBar*>(QStringLiteral("progressBar"));
                check(pageNav->parentWidget() == window.statusBar(),
                      TR("导航条挂在状态栏上（和任务进度同一个容器）"));
                check(progressHost != nullptr && progressBar != nullptr,
                      TR("状态栏上有任务进度（细条 + 百分比文字）"));
                if (progressHost != nullptr) {
                    check(progressHost->parentWidget() == window.statusBar(),
                          TR("任务进度也挂在状态栏上"));
                    check(progressHost->isHidden(),
                          TR("没有转换任务时进度整条收起（不再常驻一条空槽 + 0%）"));
                    const QRect navInWin(pageNav->mapTo(&window, QPoint(0, 0)), pageNav->size());
                    check(navInWin.bottom() >= window.height() - 6,
                          TR("导航按钮贴窗口最底一行"));
                }
                check(pageNav->findChildren<QToolButton*>().size() >= 5,
                      TR("导航条里有四个翻页缩放按钮 + 一个折叠按钮"));
                auto* nextBtn = window.findChild<QToolButton*>(QStringLiteral("nextPageButton"));
                auto* zoomInBtn = window.findChild<QToolButton*>(QStringLiteral("zoomInButton"));
                check(nextBtn != nullptr && nextBtn->isEnabled() && zoomInBtn != nullptr &&
                          zoomInBtn->isEnabled(),
                      TR("打开文档后“下一页”“放大”是可用状态（不是灰的）"));
                check(pageSpin->minimum() == 1 && pageSpin->maximum() == view->pageCount(),
                      TR("页码框范围是 1..总页数"));
                if (view->pageCount() >= 2) {
                    pageSpin->setValue(view->pageCount());
                    QApplication::processEvents();
                    check(view->currentPage() == view->pageCount(), TR("输入页码后直接跳到最后一页"));
                    pageSpin->setValue(1);
                    QApplication::processEvents();
                    check(view->currentPage() == 1, TR("再输入 1 跳回第一页"));
                }

                // 折叠按钮：收起后只剩它自己，再点回来
                auto* foldBtn = window.findChild<QToolButton*>(QStringLiteral("navFoldButton"));
                check(foldBtn != nullptr, TR("导航条最右侧有向右折叠的小按钮"));
                if (foldBtn != nullptr) {
                    foldBtn->click();
                    QApplication::processEvents();
                    bool othersHidden = pageSpin->isHidden();
                    for (auto* btn : pageNav->findChildren<QToolButton*>()) {
                        if (btn != foldBtn) othersHidden = othersHidden && !btn->isVisible();
                    }
                    check(othersHidden, TR("折叠后上一页/下一页/放大/缩小/页码/百分比全部隐藏"));
                    shoot(&window, "main-window-nav-collapsed");
                    foldBtn->click();
                    QApplication::processEvents();
                    check(!pageSpin->isHidden(), TR("再点一次导航条展开、控件都回来"));
                }
            }
        }

        shoot(merge.get(), "merge-dialog");
        shoot(extract.get(), "extract-dialog");
        shoot(convert.get(), "convert-dialog");
        if (editor) shoot(editor.get(), "page-editor-dialog");
        if (metaDlg) shoot(metaDlg.get(), "metadata-dialog");
        if (secDlg) shoot(secDlg.get(), "security-dialog");
        if (cmpDlg) shoot(cmpDlg.get(), "compress-dialog");
        if (wmDlg) shoot(wmDlg.get(), "watermark-dialog");
        if (redactDlg) shoot(redactDlg.get(), "redact-dialog");
        if (wmDlg) {
            // 再截一张图片页签的图（新增功能的视觉基线）
            auto* tabs = wmDlg->findChild<QTabWidget*>(QStringLiteral("watermarkTabs"));
            if (tabs != nullptr) {
                tabs->setCurrentIndex(1);
                QApplication::processEvents();
                shoot(wmDlg.get(), "watermark-dialog-image");
            }
        }
        if (imgDlg) shoot(imgDlg.get(), "imgtopdf-dialog");
        if (ocrDlg) shoot(ocrDlg.get(), "ocr-dialog");
        if (annotDlg) shoot(annotDlg.get(), "annot-dialog");
        if (linkDlg) shoot(linkDlg.get(), "link-dialog");
        if (findDlg) shoot(findDlg.get(), "find-replace-dialog");
        if (imgReplaceDlg) shoot(imgReplaceDlg.get(), "replace-image-dialog");
        if (formDlg) {
            shoot(formDlg.get(), "form-dialog");
            // 「制作表单」页单独留一张，方便核对字段行与框选按钮的排布
            if (auto* tabs = formDlg->findChild<QTabWidget*>(QStringLiteral("formTabs"))) {
                tabs->setCurrentIndex(1);
                QApplication::processEvents();
                shoot(formDlg.get(), "form-create-dialog");
                tabs->setCurrentIndex(0);
            }
        }

        // ---- 书签 / 目录面板：读既有目录 → 显隐 → 双击跳页 → 上移下移 → 删除 → 应用 ----
        {
            auto* bmMenu = window.findChild<QMenu*>(QStringLiteral("menuBookmark"));
            auto* bmDock = window.findChild<QDockWidget*>(QStringLiteral("bookmarkDock"));
            auto* bmTree = window.findChild<QTreeWidget*>(QStringLiteral("bookmarkTree"));
            auto* bmHide = window.findChild<QAction*>(QStringLiteral("bookmarkHideAction"));
            auto* bmShow = window.findChild<QAction*>(QStringLiteral("bookmarkShowAction"));
            check(bmMenu != nullptr && bmDock != nullptr && bmTree != nullptr,
                  TR("视图里有「书签目录」菜单 + 书签停靠面板 + 目录树"));
            check(bmHide != nullptr && bmShow != nullptr,
                  TR("「书签目录」里有显示 / 隐藏两项（和文件列表、日志窗口同一套两级写法）"));
            check(bmDock != nullptr && bmDock->parentWidget() == &window,
                  TR("书签面板是可停靠的面板（能左右挪、也能拖成独立窗口）"));

            if (bmDock != nullptr && bmHide != nullptr && bmShow != nullptr) {
                check(!bmDock->isHidden(), TR("书签面板默认显示"));
                bmHide->trigger();
                QApplication::processEvents();
                check(bmDock->isHidden(), TR("点「隐藏书签目录」后面板收起"));
                shoot(&window, "main-window-bookmark-hidden");
                bmShow->trigger();
                QApplication::processEvents();
                check(!bmDock->isHidden() && bmShow->isChecked(), TR("点「显示书签目录」后面板回来"));
            }

            // 用样本的一份副本走"列表双击 → 预览 → 读目录"，产物落在测试目录里，不写样本目录
            const std::filesystem::path workDir = pw::fsPath(dst.toUtf8().toStdString()).parent_path();
            const QString workCopy = QString::fromStdString((workDir / "ol_smoke.pdf").string());
            QFile::remove(workCopy);
            const bool copied = QFile::copy(sample, workCopy);
            check(copied, TR("把样本复制成书签测试用的副本"));
            // 主窗口里唯一的 QListWidget 就是待处理文件那个（书签面板用的是 QTreeWidget）
            auto* fileListForBm = window.findChild<QListWidget*>();
            if (copied && fileListForBm != nullptr) {
                auto* item = new QListWidgetItem(QFileInfo(workCopy).fileName(), fileListForBm);
                item->setData(Qt::UserRole, workCopy);
                fileListForBm->setCurrentItem(item);
                fileListForBm->itemDoubleClicked(item);  // 和用户双击列表项同一条路径
                QApplication::processEvents();
            }

            // 树里的条数要和 core 直接读出来的一致（不写死 12，换样本也不会误报）
            int treeCount = 0;
            bool hasNested = false;
            std::function<void(QTreeWidgetItem*)> walkTree = [&](QTreeWidgetItem* node) {
                for (int i = 0; i < node->childCount(); ++i) {
                    ++treeCount;
                    QTreeWidgetItem* child = node->child(i);
                    if (child->childCount() > 0) hasNested = true;
                    walkTree(child);
                }
            };
            if (bmTree != nullptr) walkTree(bmTree->invisibleRootItem());
            const auto refOutline = converter->pdfBackend()->outline(
                pw::fsPath(sample.toUtf8().toStdString()), std::string());
            check(refOutline.ok(), TR("core 能读出样本 PDF 既有书签"));
            check(bmTree != nullptr && treeCount == int(refOutline.value().size()),
                  TR("面板里的条目数 = core 读出的书签条数"));
            check(bmTree != nullptr && bmTree->topLevelItemCount() > 0, TR("目录树里有顶级书签"));
            check(hasNested, TR("多级目录按层级挂成了子树（不是拍平的一列）"));

            // 双击跳页：挑一条目标页 > 1 的条目
            QTreeWidgetItem* jumpTarget = nullptr;
            std::function<void(QTreeWidgetItem*)> findJump = [&](QTreeWidgetItem* node) {
                for (int i = 0; i < node->childCount() && jumpTarget == nullptr; ++i) {
                    QTreeWidgetItem* child = node->child(i);
                    if (child->data(0, Qt::UserRole).toInt() > 1 && jumpTarget == nullptr) {
                        jumpTarget = child;
                    } else {
                        findJump(child);
                    }
                }
            };
            if (bmTree != nullptr) findJump(bmTree->invisibleRootItem());
            auto* bmView = window.findChild<PdfViewWidget*>();
            check(jumpTarget != nullptr && bmView != nullptr,
                  TR("目录里有一条能跳到第 2 页及以后的书签"));
            if (jumpTarget != nullptr && bmView != nullptr && bmTree != nullptr) {
                const int page = jumpTarget->data(0, Qt::UserRole).toInt();
                bmTree->itemDoubleClicked(jumpTarget, 0);  // 和用户双击同一条路径
                QApplication::processEvents();
                check(bmView->currentPage() == page, TR("双击书签直接跳到对应页"));
            }

            auto* panel = bmDock != nullptr ? bmDock->widget() : nullptr;
            auto* upBtn = panel != nullptr ? panel->findChild<QPushButton*>(QStringLiteral("bookmarkUp")) : nullptr;
            auto* downBtn =
                panel != nullptr ? panel->findChild<QPushButton*>(QStringLiteral("bookmarkDown")) : nullptr;
            auto* rmBtn =
                panel != nullptr ? panel->findChild<QPushButton*>(QStringLiteral("bookmarkRemove")) : nullptr;
            auto* applyBtn =
                panel != nullptr ? panel->findChild<QPushButton*>(QStringLiteral("bookmarkApply")) : nullptr;
            auto* exportBtn =
                panel != nullptr ? panel->findChild<QPushButton*>(QStringLiteral("bookmarkExport")) : nullptr;
            check(panel != nullptr && panel->findChild<QPushButton*>(QStringLiteral("bookmarkAddSibling")) != nullptr &&
                      panel->findChild<QPushButton*>(QStringLiteral("bookmarkAddChild")) != nullptr &&
                      panel->findChild<QPushButton*>(QStringLiteral("bookmarkEdit")) != nullptr,
                  TR("面板有新增同级 / 新增子级 / 修改三个按钮"));
            check(upBtn != nullptr && downBtn != nullptr && rmBtn != nullptr && applyBtn != nullptr &&
                      exportBtn != nullptr,
                  TR("面板有上移 / 下移 / 删除 / 应用 / 导出"));

            // 上下移：在同层里换位，移完能原样移回来
            if (bmTree != nullptr && upBtn != nullptr && downBtn != nullptr) {
                QTreeWidgetItem* first = bmTree->topLevelItem(0);
                const QString firstName = first != nullptr ? first->text(0) : QString();
                bmTree->setCurrentItem(first);
                downBtn->click();
                QApplication::processEvents();
                check(bmTree->topLevelItemCount() > 1 && bmTree->topLevelItem(1) == first,
                      TR("点「下移」把选中书签往后挪一位"));
                upBtn->click();
                QApplication::processEvents();
                check(bmTree->topLevelItem(0) == first && first->text(0) == firstName,
                      TR("再点「上移」挪回原位"));
            }

            // 删除最后一条，然后应用：写回的书签条数 = 面板上剩下的条数
            if (bmTree != nullptr && rmBtn != nullptr) {
                const int before = bmTree->topLevelItemCount();
                const int beforeAll = treeCount;
                QTreeWidgetItem* victim = bmTree->topLevelItem(before - 1);
                // 删掉的可能是带子级的顶级条目，整棵子树都要算进去
                int removed = 0;
                std::function<void(QTreeWidgetItem*)> countSubtree = [&](QTreeWidgetItem* node) {
                    if (node == nullptr) return;
                    ++removed;
                    for (int i = 0; i < node->childCount(); ++i) countSubtree(node->child(i));
                };
                countSubtree(victim);
                bmTree->setCurrentItem(victim);
                rmBtn->click();
                QApplication::processEvents();
                check(bmTree->topLevelItemCount() == before - 1, TR("点「删除」去掉一条顶级书签"));
                treeCount = beforeAll - removed;
            }
            if (bmTree != nullptr && applyBtn != nullptr && !workCopy.isEmpty()) {
                applyBtn->click();
                QApplication::processEvents();
                // 「应用」弹的是非阻塞提示框，关掉它免得挡住后面的截图
                for (auto* box : window.findChildren<QMessageBox*>()) box->close();
                QApplication::processEvents();
                const std::filesystem::path applied = workDir / "ol_smoke_书签.pdf";
                check(std::filesystem::exists(applied), TR("点「应用」把书签另存成了 <原名>_书签.pdf"));
                const auto appliedOutline = converter->pdfBackend()->outline(applied, std::string());
                check(appliedOutline.ok() && int(appliedOutline.value().size()) == treeCount,
                      TR("写回去的书签条数 = 面板上剩下的条数"));
                int withPage = 0;
                int nested = 0;
                if (appliedOutline.ok()) {
                    for (const pw::OutlineItem& it : appliedOutline.value()) {
                        if (it.page > 0) ++withPage;
                        if (it.level > 0) ++nested;
                    }
                }
                check(appliedOutline.ok() && withPage == treeCount, TR("写回去的每条书签都还带着页码"));
                check(nested > 0, TR("写回去以后子级书签的层级没丢"));
            }

            // 面板在书签与"目录"之间只有一棵树：这个文档本来就有目录，所以上面这些也是"编辑既有目录"
            shoot(&window, "main-window-bookmarks");
        }

        // ---- 预览里就地编辑：框住一块就改、拖个框打字就加，写完预览自动重载 ----
        {
            const std::filesystem::path workDir =
                pw::fsPath(dst.toUtf8().toStdString()).parent_path();
            const std::filesystem::path srcCopy = workDir / "inline_smoke.pdf";
            QFile::remove(QString::fromStdString(srcCopy.string()));
            check(QFile::copy(sample, QString::fromStdString(srcCopy.string())),
                  TR("把样本复制成就地编辑用的副本（不碰原样本）"));

            auto* view = window.findChild<PdfViewWidget*>();
            QString openErr;
            const QString srcPath = QString::fromStdString(srcCopy.string());
            check(view != nullptr && view->openDocument(srcPath, &openErr),
                  TR("预览里打开了就地编辑用的副本"));
            if (view != nullptr) view->showPage(2);
            QApplication::processEvents();

            // 第 2 页 "instructions for" 那一块（和 CLI find 出来的矩形是同一个）
            const QRectF block(315.0, 203.3, 64.5, 14.3);
            const QString outPath = window.previewReplaceText(2, block, "SMOKE-REPLACED", false);
            check(!outPath.isEmpty() && QFileInfo::exists(outPath),
                  TR("预览里框住一块就能改字出件（不用开窗口填坐标）"));
            check(QFileInfo(outPath).fileName() == QStringLiteral("inline_smoke") + TR("_已编辑.pdf"),
                  TR("改完的文件叫 <原名>_已编辑.pdf"));
            check(view != nullptr && view->currentPath() == outPath, TR("改完预览自动切到结果文件"));
            check(view != nullptr && view->currentPage() == 2, TR("改完预览还停在原来那一页"));

            auto hits = converter->pdfBackend()->findText(
                pw::fsPath(outPath.toUtf8().toStdString()), std::string("SMOKE-REPLACED"));
            check(hits.ok() && !hits.value().empty(), TR("改进去的新文字能在结果文件里搜到"));
            check(hits.ok() && !hits.value().empty() && hits.value().front().page == 1,
                  TR("新文字落在第 2 页（0 基页号 1）"));

            // 只该动这一块：拿第 9 页文本对比，必须一字不差
            bool bothOpen = false;
            std::string t9orig;
            std::string t9edit;
            {
                // 用完就放：这两个文档握着文件句柄，不放掉后面“原地加字”会删不掉旧件
                auto docOrig = converter->pdfBackend()->open(pw::fsPath(srcCopy.string()));
                auto docEdit = converter->pdfBackend()->open(pw::fsPath(outPath.toUtf8().toStdString()));
                bothOpen = docOrig.ok() && docEdit.ok();
                if (bothOpen) {
                    docOrig.value()->pageText(8, &t9orig);
                    docEdit.value()->pageText(8, &t9edit);
                }
            }
            check(bothOpen && t9orig == t9edit, TR("改第 2 页一块，第 9 页文本一字未动"));

            // 加文字：拖个框直接打字
            const QString addPath = window.previewAddText(3, QRectF(60.0, 600.0, 260.0, 22.0),
                                                          TR("加字冒烟 ABC 123"));
            if (addPath.isEmpty() || !QFileInfo::exists(addPath)) {
                if (auto* lv = window.findChild<QPlainTextEdit*>(QStringLiteral("logView"))) {
                    std::printf("---- UI 日志尾部 ----\n%s\n",
                                lv->toPlainText().right(800).toLocal8Bit().constData());
                }
            }
            check(!addPath.isEmpty() && QFileInfo::exists(addPath),
                  TR("拖个框直接打字就能往页面上加文字"));
            auto added = converter->pdfBackend()->findText(pw::fsPath(addPath.toUtf8().toStdString()),
                                                           std::string("加字冒烟"));
            check(added.ok() && added.value().size() == 1,
                  TR("加进去的文字能在结果文件里搜到（中文也认）"));

            // 连改 12 次，走真实链路（右键选动作 → 拖框 → 写回），只跳过输入框：
            // 崩溃、跳回首页、视图位置乱跑都在这一轮里压出来
            const int stressPageBefore = view != nullptr ? view->currentPage() : 0;
            const int stressScrollBefore = view != nullptr ? view->verticalScrollValue() : -1;
            int stressOk = 0;
            for (int i = 0; i < 12; ++i) {
                const QString tag = TR("压测%1").arg(i + 1);
                // 9 = 改字，13 = 加字，10 = 删字（与 MainWindow 里的 InlineAction 一致）
                const int action = (i % 3 == 0) ? 9 : (i % 3 == 1 ? 13 : 10);
                window.previewInlineEditForTest(action, 3, QRectF(60.0, 560.0 + i * 18.0, 200.0, 18.0), tag);
                QApplication::processEvents();
                const QString out = QString::fromStdString(
                    (workDir / (std::string("inline_smoke") + pw::i18n::t("_已编辑.pdf"))).string());
                if (QFileInfo::exists(out)) ++stressOk;
            }
            check(stressOk == 12, TR("同一页连改 12 次（改字/加字/删字交替）不崩、每次都出件"));
            check(view != nullptr && view->currentPage() == stressPageBefore,
                  TR("连改之后页码没变（没跳回首页）"));
            check(view != nullptr && view->verticalScrollValue() == stressScrollBefore,
                  TR("连改之后滚动位置没变（视图停在原处）"));
            auto stressHits = converter->pdfBackend()->findText(
                workDir / (std::string("inline_smoke") + pw::i18n::t("_已编辑.pdf")),
                std::string("\u538b\u6d4b11"));
            check(stressHits.ok() && !stressHits.value().empty(),
                  TR("第 11 次加进去的字也能在产物里搜到"));

            // 真实交互顺序压测：每轮先"拖个框"（这会建 QRubberBand，父是页 label），
            // 再写回重载（页 label 整批重建）。上一版第二轮拖框就会踩到已销毁的橡皮筋而崩。
            if (view != nullptr) view->showPage(3);
            QApplication::processEvents();
            int rectHits = 0;
            if (view != nullptr) {
                QObject::connect(view, &PdfViewWidget::rectSelected,
                                 [&rectHits](int, const QRectF&) { ++rectHits; });
            }
            const int dragScrollBefore = view != nullptr ? view->verticalScrollValue() : -1;
            int dragCycles = 0;
            for (int i = 0; i < 12; ++i) {
                QLabel* pageLabel = view->pageLabelAt(3);
                if (pageLabel != nullptr) {
                    view->setSelectMode(true);
                    const QPointF a(40.0, 40.0);
                    const QPointF b(140.0, 90.0);
                    QMouseEvent press(QEvent::MouseButtonPress, a, pageLabel->mapToGlobal(a.toPoint()),
                                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QMouseEvent move(QEvent::MouseMove, b, pageLabel->mapToGlobal(b.toPoint()),
                                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
                    QMouseEvent rel(QEvent::MouseButtonRelease, b, pageLabel->mapToGlobal(b.toPoint()),
                                    Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                    QApplication::sendEvent(pageLabel, &press);
                    QApplication::sendEvent(pageLabel, &move);
                    QApplication::sendEvent(pageLabel, &rel);
                    QApplication::processEvents();
                    ++dragCycles;
                }
                window.previewInlineEditForTest(i % 2 == 0 ? 9 : 13, 3,
                                                QRectF(60.0, 400.0 + i * 20.0, 200.0, 18.0),
                                                TR("框后%1").arg(i + 1));
                QApplication::processEvents();
            }
            check(dragCycles == 12, TR("拖框 12 轮都真的走到了（每轮都能建起选择框）"));
            check(rectHits == 12, TR("12 轮拖框松手都发出了框选信号（每轮都真的走完框选）"));
            check(view != nullptr && view->verticalScrollValue() == dragScrollBefore,
                  TR("拖框 + 写回交替 12 轮后滚动位置仍未变"));

            // 完整交互压测：和真人操作同一条路——startInlineEdit 进框选态 → 拖框 →
            // 选中就触发 applyInlineEdit → 弹模态输入框（用定时器代填并回车）→ 写回重载。
            // 这一轮做的是"再拖一次框"，正是上一版踩到已销毁橡皮筋的地方。
            int dialogCycles = 0;
            int dialogFilled = 0;
            for (int i = 0; i < 6; ++i) {
                const QString body = TR("对话%1").arg(i + 1);
                if (!QMetaObject::invokeMethod(&window, "startInlineEdit", Q_ARG(int, 13))) break;
                QApplication::processEvents();
                // invokeMethod 只负责把 inlineAction_ 设好；这里再显式确认框选态已开，
                // 把"没弹框"和"事件没送到"两件事分开
                if (view != nullptr) view->setSelectMode(true);

                QLabel* pageLabel = view->pageLabelAt(3);
                if (pageLabel == nullptr) break;
                // 模态输入框一出来就填好并回车（30ms 足够让 exec 进入嵌套事件循环）
                // 输入框是模态的，只能在它的嵌套事件循环里代填：每 50ms 试一次
                auto* poll = new QTimer(&window);
                poll->setInterval(50);
                poll->setProperty("tries", 0);
                QObject::connect(poll, &QTimer::timeout, poll, [body, poll, &dialogFilled]() {
                    const int tries = poll->property("tries").toInt() + 1;
                    poll->setProperty("tries", tries);
                    for (QWidget* w : QApplication::topLevelWidgets()) {
                        auto* dlg = qobject_cast<QInputDialog*>(w);
                        if (dlg == nullptr || !dlg->isVisible()) continue;
                        if (auto* edit = dlg->findChild<QLineEdit*>()) edit->setText(body);
                        dlg->accept();
                        ++dialogFilled;
                        poll->stop();
                        poll->deleteLater();
                        return;
                    }
                    if (tries > 40) {
                        poll->stop();
                        poll->deleteLater();
                    }
                });
                poll->start();
                const QPointF a(60.0, 200.0 + i * 24.0);
                const QPointF b(260.0, 218.0 + i * 24.0);
                QMouseEvent press(QEvent::MouseButtonPress, a, pageLabel->mapToGlobal(a.toPoint()),
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QMouseEvent move(QEvent::MouseMove, b, pageLabel->mapToGlobal(b.toPoint()), Qt::NoButton,
                                 Qt::LeftButton, Qt::NoModifier);
                QMouseEvent rel(QEvent::MouseButtonRelease, b, pageLabel->mapToGlobal(b.toPoint()),
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(pageLabel, &press);
                QApplication::sendEvent(pageLabel, &move);
                QApplication::sendEvent(pageLabel, &rel);
                QApplication::processEvents();
                ++dialogCycles;
            }
            check(rectHits == 18, TR("6 轮完整交互也是每轮都真的走完了框选"));
            check(dialogFilled == 6, TR("模态输入框 6 轮都被真正填好并回车"));
            check(dialogCycles == 6, TR("走完整交互（拖框 → 模态输入框 → 写回）连做 6 轮不崩"));
            auto dialogHits = converter->pdfBackend()->findText(
                workDir / (std::string("inline_smoke") + pw::i18n::t("_已编辑.pdf")),
                std::string("对话6"));
            check(dialogHits.ok() && !dialogHits.value().empty(),
                  TR("第 6 轮通过输入框加的字也进了产物"));
            check(view != nullptr && view->verticalScrollValue() == dragScrollBefore,
                  TR("6 轮交互压测后滚动位置还没变"));

            shoot(&window, "main-window-inline-edit");
        }

        // ---- 批量菜单：九类操作（含批量转换），线程池并行（一线程一文件），真跑真出件 ----
        {
            auto* batchMenu = window.findChild<QMenu*>(QStringLiteral("menuBatch"));
            int batchOps = 0;
            if (batchMenu != nullptr) {
                for (auto* act : batchMenu->actions()) {
                    if (!act->isSeparator()) ++batchOps;
                }
            }
            check(batchMenu != nullptr && batchOps == 9, TR("批量菜单挂着 9 个操作"));
            if (!sample.isEmpty()) {
                const QString batchDir = QDir::temp().filePath(QStringLiteral("jianxpdf-batch-smoke"));
                QDir(batchDir).removeRecursively();
                QDir().mkpath(batchDir);
                // 三份同内容不同名的 PDF：验证并行出件互不覆盖
                QStringList batchFiles;
                for (int i = 1; i <= 3; ++i) {
                    const QString copy = batchDir + QStringLiteral("/b%1.pdf").arg(i);
                    const bool copied = QFile::copy(sample, copy);
                    std::printf("batch copy %d -> %d (%s)\n", i, copied ? 1 : 0,
                                copy.toUtf8().constData());
                    batchFiles << copy;
                }
                check(QFileInfo::exists(batchFiles.first()), TR("批量冒烟的样本副本建出来了"));
                const QString outRoot = batchDir + QStringLiteral("/out");
                QDir().mkpath(outRoot);

                // 批量红敏脱敏：六类复选框要真的排进参数区，默认全选
                {
                    BatchDialog redactBatch(converter->pdfBackend(), BatchOp::Redact, batchFiles,
                                            nullptr);
                    redactBatch.show();
                    QApplication::processEvents(QEventLoop::AllEvents, 20);
                    const char* kinds[] = {"batchRedactPhone",   "batchRedactIdCard",
                                           "batchRedactBankCard", "batchRedactPassport",
                                           "batchRedactEmail",    "batchRedactAddress"};
                    int checkedKinds = 0;
                    for (const char* name : kinds) {
                        auto* cb = redactBatch.findChild<QCheckBox*>(QString::fromLatin1(name));
                        if (cb != nullptr && cb->isChecked()) ++checkedKinds;
                    }
                    check(checkedKinds == 6, TR("批量红敏脱敏有六类复选框且默认全选"));
                    QDir().mkpath(shotDir);
                    check(redactBatch.grab().save(
                              QDir(shotDir).filePath(QStringLiteral("batch-redact-dialog.png")),
                              "PNG"),
                          TR("批量红敏脱敏窗口截成了 batch-redact-dialog.png"));
                }

                // 起一轮批量并转事件循环等它收尾；configure 负责把参数填成合法值
                const auto runBatch = [&](BatchOp op, const QStringList& inputs,
                                          auto configure) -> QString {
                    BatchDialog dlg(converter->pdfBackend(), op, inputs, nullptr);
                    dlg.findChild<QLineEdit*>(QStringLiteral("batchOutDir"))->setText(outRoot);
                    configure(dlg);
                    auto* start = dlg.findChild<QPushButton*>(QStringLiteral("batchStartButton"));
                    start->click();
                    QElapsedTimer timer;
                    timer.start();
                    while (!start->isEnabled() && timer.elapsed() < 180000) {
                        QApplication::processEvents(QEventLoop::AllEvents, 20);
                        QThread::msleep(10);
                    }
                    check(start->isEnabled(),
                          TR("批量%1在超时前收尾").arg(BatchDialog::opName(op)));
                    const QString status =
                        dlg.findChild<QLabel*>(QStringLiteral("batchStatus"))->text();
                    std::printf("batch status: %s\n", status.toUtf8().constData());
                    // 现在的汇总行是带颜色富文本，比较前去掉标签
                    return QTextDocumentFragment::fromHtml(status).toPlainText();
                };
                const QString allOk = TR("全部完成：成功 %1，失败 %2，跳过 %3").arg(3).arg(0).arg(0);

                // 「源文件打开密码」必须真的排进布局：曾经只 new 不 addRow，控件会浮在窗口左上角盖住说明文字
                {
                    BatchDialog layoutDlg(converter->pdfBackend(), BatchOp::Split, batchFiles, nullptr);
                    layoutDlg.show();
                    QApplication::processEvents(QEventLoop::AllEvents, 20);
                    auto* pwd = layoutDlg.findChild<QLineEdit*>(QStringLiteral("batchSrcPassword"));
                    auto* fileList = layoutDlg.findChild<QListWidget*>(QStringLiteral("batchFileList"));
                    check(pwd != nullptr && pwd->isVisibleTo(&layoutDlg), TR("批量窗口有源文件密码框"));
                    const int pwdTop =
                        pwd != nullptr ? pwd->mapTo(&layoutDlg, QPoint(0, 0)).y() : -1;
                    const int listBottom =
                        fileList != nullptr
                            ? fileList->mapTo(&layoutDlg, QPoint(0, fileList->height())).y()
                            : 0;
                    std::printf("batch pwd top=%d, list bottom=%d\n", pwdTop, listBottom);
                    check(pwdTop > listBottom,
                          TR("源文件密码框排在文件列表下方，没有压在顶部说明文字上"));
                    QDir().mkpath(shotDir);
                    const QString shot =
                        QDir(shotDir).filePath(QStringLiteral("batch-split-dialog.png"));
                    check(layoutDlg.grab().save(shot, "PNG"), TR("批量拆分窗口截成了 batch-split-dialog.png"));
                }

                // 加密源文件：填上「源文件打开密码」后批量拆分应当成功（拆分以前拿不到密码，加密件必然失败）
                {
                    const QString encCopy = batchDir + QStringLiteral("/b1-enc.pdf");
                    const auto encSt = converter->pdfBackend()->encrypt(
                        pw::fsPath(batchFiles.first().toUtf8().toStdString()),
                        pw::fsPath(encCopy.toUtf8().toStdString()), "s3cret", "", 0, "");
                    check(encSt.ok(), TR("批量冒烟造出了一份加密样本"));
                    const QString encStatus = runBatch(
                        BatchOp::Split, {encCopy},
                        [](BatchDialog& d) {
                            d.findChild<QLineEdit*>(QStringLiteral("batchSrcPassword"))
                                ->setText(QStringLiteral("s3cret"));
                        });
                    check(encStatus == TR("全部完成：成功 %1，失败 %2，跳过 %3").arg(1).arg(0).arg(0),
                          TR("加密源文件的批量拆分全部成功"));
                }

                // 拆分：每个源文件一个子文件夹
                QString st = runBatch(BatchOp::Split, batchFiles, [](BatchDialog& d) {
                    d.findChild<QSpinBox*>(QStringLiteral("batchPagesPerFile"))->setValue(1);
                });
                check(st == allOk, TR("批量拆分 3 个文件全部成功"));
                check(!QDir(outRoot + QStringLiteral("/b1") + TR("_拆分"))
                             .entryList({QStringLiteral("*.pdf")}, QDir::Files)
                             .isEmpty(),
                      TR("批量拆分给 b1 建了子文件夹并出件"));

                // 抽取：同一份页码范围套到每个文件
                st = runBatch(BatchOp::Extract, batchFiles, [](BatchDialog& d) {
                    d.findChild<QLineEdit*>(QStringLiteral("batchPageSpec"))->setText(QStringLiteral("1"));
                });
                check(st == allOk, TR("批量抽取 3 个文件全部成功"));
                check(QFileInfo::exists(outRoot + QStringLiteral("/b2") + TR("_抽取") + QStringLiteral(".pdf")),
                      TR("批量抽取出件存在"));

                // 元数据：统一写标题，读回来验证
                st = runBatch(BatchOp::Metadata, batchFiles, [](BatchDialog& d) {
                    d.findChild<QLineEdit*>(QStringLiteral("batchMetaTitle"))->setText(QStringLiteral("batch-smoke"));
                });
                check(st == allOk, TR("批量元数据 3 个文件全部成功"));
                {
                    auto meta = converter->pdfBackend()->metadata(pw::fsPath(
                        (outRoot + QStringLiteral("/b3") + TR("_元数据") + QStringLiteral(".pdf")).toUtf8().toStdString()));
                    check(meta.ok() && meta.value().title == "batch-smoke",
                          TR("批量写入的元数据能读回来"));
                }

                // 加密 → 解密一个来回
                st = runBatch(BatchOp::Security, batchFiles, [](BatchDialog& d) {
                    d.findChild<QLineEdit*>(QStringLiteral("batchUserPassword"))->setText(QStringLiteral("pw123"));
                });
                check(st == allOk, TR("批量加密 3 个文件全部成功"));
                QStringList encFiles;
                for (int i = 1; i <= 3; ++i) {
                    encFiles << outRoot + QStringLiteral("/b%1").arg(i) + TR("_加密") + QStringLiteral(".pdf");
                }
                st = runBatch(BatchOp::Security, encFiles, [](BatchDialog& d) {
                    d.findChild<QComboBox*>(QStringLiteral("batchSecurityMode"))->setCurrentIndex(1);
                    d.findChild<QLineEdit*>(QStringLiteral("batchUserPassword"))->setText(QStringLiteral("pw123"));
                });
                check(st == allOk, TR("批量解密 3 个文件全部成功"));

                // 压缩
                st = runBatch(BatchOp::Compress, batchFiles, [](BatchDialog&) {});
                check(st == allOk, TR("批量压缩 3 个文件全部成功"));

                // 水印（文字）
                st = runBatch(BatchOp::Watermark, batchFiles, [](BatchDialog& d) {
                    d.findChild<QLineEdit*>(QStringLiteral("batchWatermarkText"))->setText(QStringLiteral("SMOKE"));
                });
                check(st == allOk, TR("批量水印 3 个文件全部成功"));

                // OCR：引擎可用性随系统，只要求整轮收尾、状态给出汇总
                st = runBatch(BatchOp::Ocr, batchFiles, [](BatchDialog&) {});
                check(st.startsWith(TR("全部完成：")) && st.count(TR("，")) == 2,
                      TR("批量 OCR 整轮收尾并给出汇总"));

                // 批量转换：PDF -> Word 不依赖 LibreOffice，真跑一轮；无 LO 时切 PDF 目标要出提示
                {
                    BatchDialog convDlg(converter->pdfBackend(), converter, BatchOp::Convert,
                                        batchFiles, nullptr);
                    convDlg.findChild<QLineEdit*>(QStringLiteral("batchOutDir"))->setText(outRoot);
                    auto* target = convDlg.findChild<QComboBox*>(QStringLiteral("batchConvertTarget"));
                    auto* notice = convDlg.findChild<QLabel*>(QStringLiteral("batchConvertNotice"));
                    auto* start = convDlg.findChild<QPushButton*>(QStringLiteral("batchStartButton"));
                    check(target != nullptr && notice != nullptr && start != nullptr,
                          TR("批量转换窗口有目标格式与提示行"));
                    check(target != nullptr
                              && target->currentData().toString() == QStringLiteral("docx"),
                          TR("批量转换默认目标是 PDF 转 Word"));
                    if (!converter->officeAvailable()) {
                        target->setCurrentIndex(0);   // pdf
                        check(notice->text().contains(TR("没有 LibreOffice")),
                              TR("没有 LibreOffice 时批量转换切 PDF 目标给出提示"));
                        // 点“开始”应弹「没有 LibreOffice」：定时器在模态框里把它关掉再断言
                        QString boxTitle;
                        QString boxText;
                        QTimer::singleShot(0, [&] {
                            if (auto* box = qobject_cast<QMessageBox*>(
                                    QApplication::activeModalWidget())) {
                                boxTitle = box->windowTitle();
                                boxText = box->text();
                                box->accept();
                            }
                        });
                        start->click();
                        check(boxTitle == TR("没有 LibreOffice")
                                  && boxText.contains(TR("没有 LibreOffice")),
                              TR("批量转换无 LibreOffice 时弹出“没有 LibreOffice”错误"));
                        check(start->isEnabled(), TR("报错后没有启动批量转换任务"));
                    }
                    target->setCurrentIndex(1);       // docx：这批样本是 PDF，方向匹配
                    QDir().mkpath(shotDir);
                    check(convDlg.grab().save(
                              QDir(shotDir).filePath(QStringLiteral("batch-convert-dialog.png")),
                              "PNG"),
                          TR("批量转换窗口截成了 batch-convert-dialog.png"));
                    start->click();
                    QElapsedTimer timer;
                    timer.start();
                    while (!start->isEnabled() && timer.elapsed() < 180000) {
                        QApplication::processEvents(QEventLoop::AllEvents, 20);
                        QThread::msleep(10);
                    }
                    check(start->isEnabled(), TR("批量转换在超时前收尾"));
                    const QString status = QTextDocumentFragment::fromHtml(
                                               convDlg.findChild<QLabel*>(QStringLiteral("batchStatus"))->text())
                                               .toPlainText();
                    std::printf("batch convert status: %s\n", status.toUtf8().constData());
                    check(status == allOk, TR("批量转换 PDF -> Word 3 个文件全部成功"));
                    check(QFileInfo::exists(outRoot + QStringLiteral("/b1.docx")),
                          TR("批量转换出件 b1.docx 存在"));
                }
            }
        }

        // ---- 视图状态持久化：藏起来的面板、挪过去的停靠侧、收起的导航条，重开一次还在 ----
        {
            QAction* hideLogAgain = window.findChild<QAction*>(QStringLiteral("logHideAction"));
            QAction* hideFilesAgain = window.findChild<QAction*>(QStringLiteral("fileHideAction"));
            QAction* toRightAgain = window.findChild<QAction*>(QStringLiteral("dockRightAction"));
            QToolButton* foldAgain = window.findChild<QToolButton*>(QStringLiteral("navFoldButton"));
            check(hideLogAgain != nullptr && hideFilesAgain != nullptr && toRightAgain != nullptr &&
                      foldAgain != nullptr,
                  TR("持久化测试要用的四个动作都在"));
            if (hideLogAgain != nullptr && hideFilesAgain != nullptr && toRightAgain != nullptr) {
                // 顺序有意义：先切靠右（会自动把面板显示出来）→ 收起导航条 → 最后再做隐藏类动作
                QAction* hideBmAgain = window.findChild<QAction*>(QStringLiteral("bookmarkHideAction"));
                toRightAgain->trigger();
                if (foldAgain != nullptr) foldAgain->click();
                hideLogAgain->trigger();
                hideFilesAgain->trigger();
                if (hideBmAgain != nullptr) hideBmAgain->trigger();
                QApplication::processEvents();
            }
            // 页面版式也一起记：这次切成双页，重开后还得是双页
            QAction* duoAgain = window.findChild<QAction*>(QStringLiteral("layoutDuoAction"));
            check(duoAgain != nullptr, TR("持久化测试要用的版式动作在"));
            if (duoAgain != nullptr) duoAgain->trigger();
            QApplication::processEvents();
            window.close();  // closeEvent 里写 INI
            QApplication::processEvents();

            MainWindow second(converter, jobs);  // 同一个 INI，重开一次
            second.show();
            QApplication::processEvents();
            auto* logSecond = second.findChild<QPlainTextEdit*>(QStringLiteral("logView"));
            auto* dockSecond = second.findChild<QDockWidget*>(QStringLiteral("fileDock"));
            auto* rightSecond = second.findChild<QAction*>(QStringLiteral("dockRightAction"));
            check(logSecond != nullptr && logSecond->isHidden(), TR("重开后日志窗口仍是隐藏状态"));
            check(dockSecond != nullptr && dockSecond->isHidden(), TR("重开后文件列表仍是隐藏状态"));
            check(rightSecond != nullptr && rightSecond->isChecked(), TR("重开后文件列表仍是靠右"));
            auto* bmSecond = second.findChild<QDockWidget*>(QStringLiteral("bookmarkDock"));
            check(bmSecond != nullptr && bmSecond->isHidden(), TR("重开后书签面板仍是隐藏状态"));
            // 收尾把书签面板放回显示，别让下一次启动少一块
            QAction* bmShowSecond = second.findChild<QAction*>(QStringLiteral("bookmarkShowAction"));
            if (bmShowSecond != nullptr) bmShowSecond->trigger();
            QApplication::processEvents();
            auto* viewSecond = second.findChild<PdfViewWidget*>();
            check(viewSecond != nullptr && viewSecond->isNavCollapsed(), TR("重开后底部导航条仍是收起状态"));
            // 版式恢复：上次退出前切到了双页，这次打开还是双页（菜单勾选也跟着）
            QAction* duoSecond = second.findChild<QAction*>(QStringLiteral("layoutDuoAction"));
            check(viewSecond != nullptr && viewSecond->layoutMode() == PdfViewWidget::LayoutMode::Duo,
                  TR("重开后页面版式仍是双页"));
            check(duoSecond != nullptr && duoSecond->isChecked(), TR("重开后双页的菜单勾选还在"));
            // 收尾切回单页再关，别让下一次启动默认就是双页
            QAction* singleSecond = second.findChild<QAction*>(QStringLiteral("layoutSingleAction"));
            if (singleSecond != nullptr) singleSecond->trigger();
            QApplication::processEvents();
            check(QDir(settingsDir).exists(), TR("视图状态确实写进了 INI 目录"));
            second.close();
        }

        std::printf("smoke done, failures=%d\n", failures);
        app.exit(failures == 0 ? 0 : 1);
    });
    return app.exec();
}
