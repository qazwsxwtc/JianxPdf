#pragma once

#include <functional>

#include <QCursor>
#include <QDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QLabel>
#include <QMainWindow>
#include <QMessageBox>
#include <QObject>
#include <QProgressBar>
#include <QStatusBar>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QToolTip>
#include <QtConcurrent/QtConcurrentRun>

#include "I18nUi.h"
#include "PdfViewWidget.h"
#include "jianxpdf/redact.hpp"
#include "jianxpdf/result.hpp"

// ---------------------------------------------------------------------------
// 「在预览里框选」的进入/退出（批注 / 超链接 / 替换图片 / 手写签名共用）。
//
// 这些窗口都是用 exec() 开的模态窗口：模态期间主窗口收不到鼠标，
// 预览也被窗口本身挡住，用户根本拖不了框。Qt 判断"是否被模态挡住"看的是
// 模态窗口**是否可见**，所以这里先把自己 hide() 起来，主窗口立刻可交互，
// 拖完框再由 rectSelected 槽把窗口 show 回来。
// ---------------------------------------------------------------------------
inline void enterPickMode(QDialog* dlg, PdfViewWidget* viewer, bool* picking, const QString& source) {
    if (viewer == nullptr || viewer->currentPath().isEmpty()) {
        QMessageBox::information(dlg, TR("没有预览"),
                                 TR("先在主窗口预览这个 PDF，再回来点框选。"));
        return;
    }
    // 预览里必须是同一个文件，否则框出来的坐标会落到别的页面上
    const QString shown = QFileInfo(viewer->currentPath()).canonicalFilePath();
    const QString wanted = QFileInfo(source).canonicalFilePath();
    if (!shown.isEmpty() && !wanted.isEmpty() && shown != wanted) {
        QMessageBox::information(
            dlg, TR("预览的不是这个文件"),
            TR("正在编辑：%1\n预览里打开的是：%2\n\n先在主窗口打开要编辑的文件，再来框选。")
                .arg(source, viewer->currentPath()));
        return;
    }
    *picking = true;
    viewer->setSelectMode(true);

    QWidget* main = dlg->parentWidget() != nullptr ? dlg->parentWidget()->window() : nullptr;
    dlg->hide();
    if (main != nullptr) {
        main->raise();
        main->activateWindow();
        if (auto* mw = qobject_cast<QMainWindow*>(main)) {
            mw->statusBar()->showMessage(
                TR("框选中：在预览上按住左键拖一个框，松手后自动回到窗口（30 秒不拖框会自动返回）"),
                3000);
        }
    }
    QToolTip::showText(QCursor::pos(),
                       TR("在预览区按住左键拖一个框，松开后自动回到这个窗口"), main);

    // 兜底：窗口藏着又没有框选时，不能让它一直不回来
    QTimer::singleShot(30000, dlg, [dlg, viewer, picking]() {
        if (!*picking) return;
        *picking = false;
        viewer->setSelectMode(false);
        dlg->show();
        dlg->raise();
        dlg->activateWindow();
    });
}

inline void finishPickMode(QDialog* dlg, PdfViewWidget* viewer, bool* picking) {
    *picking = false;
    if (viewer != nullptr) viewer->setSelectMode(false);
    dlg->show();
    dlg->raise();
    dlg->activateWindow();
}

// 手绘版：和框选一样要把模态窗口藏起来，只是预览切到墨水模式
inline bool enterInkPickMode(QDialog* dlg, PdfViewWidget* viewer, bool* picking,
                             const QString& source) {
    if (viewer == nullptr || viewer->currentPath().isEmpty()) {
        QMessageBox::information(dlg, TR("没有预览"),
                                 TR("先在主窗口预览这个 PDF，再回来手绘。"));
        return false;
    }
    const QString shown = QFileInfo(viewer->currentPath()).canonicalFilePath();
    const QString wanted = QFileInfo(source).canonicalFilePath();
    if (!shown.isEmpty() && !wanted.isEmpty() && shown != wanted) {
        QMessageBox::information(
            dlg, TR("预览的不是这个文件"),
            TR("正在编辑：%1\n预览里打开的是：%2\n\n先在主窗口打开要编辑的文件，再来手绘。")
                .arg(source, viewer->currentPath()));
        return false;
    }
    *picking = true;
    viewer->setInkMode(true);

    QWidget* main = dlg->parentWidget() != nullptr ? dlg->parentWidget()->window() : nullptr;
    dlg->hide();
    if (main != nullptr) {
        main->raise();
        main->activateWindow();
        if (auto* mw = qobject_cast<QMainWindow*>(main)) {
            mw->statusBar()->showMessage(
                TR("手绘中：在预览上按住左键画，松手后自动回到窗口（30 秒不动会自动返回）"),
                3000);
        }
    }
    QToolTip::showText(QCursor::pos(), TR("按住左键在预览上画一笔"), main);

    QTimer::singleShot(30000, dlg, [dlg, viewer, picking]() {
        if (!*picking) return;
        *picking = false;
        viewer->setInkMode(false);
        dlg->show();
        dlg->raise();
        dlg->activateWindow();
    });
    return true;
}

// 转换类窗口可入列的文档扩展名（小写、不带点）。批量转换与「转换」窗口共用一份，
// 免得两处过滤器各写一套、拖入时一边收一边不收。
inline QStringList convertibleExtensions() {
    return {QStringLiteral("pdf"), QStringLiteral("docx"), QStringLiteral("doc"),
            QStringLiteral("odt"), QStringLiteral("rtf"), QStringLiteral("txt"),
            QStringLiteral("xlsx"), QStringLiteral("pptx")};
}

// 与 convertibleExtensions 对应的文件对话框过滤器
inline QString convertibleFileFilter() {
    return TR("文档 (*.pdf *.docx *.doc *.odt *.rtf *.txt *.xlsx *.pptx);;所有文件 (*.*)");
}

// 五个文档级工具窗口共用的"默认输出名"规则：<源目录>/<源主名><后缀>.pdf
// 放在头里 inline，避免每个对话框各写一份。
inline QString suggestPdfOutput(const QString& source, const QString& suffix) {
    const QFileInfo fi(source);
    if (fi.absolutePath().isEmpty()) return QString();
    return fi.absolutePath() + QLatin1Char('/') + fi.completeBaseName() + suffix + QStringLiteral(".pdf");
}

// 结果统计行的统一配色：整行加粗，成功蓝、失败红、跳过绿。
// 各工具窗口的"全部完成：…"都走这一个函数，颜色和措辞不会再各写一套。
inline QString resultSummaryHtml(int ok, int fail, int skip,
                                 const QString& prefix = QString()) {
    QString html = QStringLiteral(
        "<b>%1<span style=\"color:#1565C0;\">%2</span>%3"
        "<span style=\"color:#C62828;\">%4</span>%5"
        "<span style=\"color:#2E7D32;\">%6</span></b>");
    html = html.arg(prefix.isEmpty() ? TR("全部完成：") : prefix)
               .arg(TR("成功 %1").arg(ok))
               .arg(TR("，"))
               .arg(TR("失败 %1").arg(fail))
               .arg(TR("，"))
               .arg(TR("跳过 %1").arg(skip));
    return html;
}

// 脱敏类型的中文名（复选框、日志、完成提示共用一份，别各写一套）
inline QString redactKindName(unsigned kind) {
    switch (kind) {
        case pw::RedactPhone: return TR("手机号");
        case pw::RedactIdCard: return TR("身份证号");
        case pw::RedactBankCard: return TR("银行卡号");
        case pw::RedactPassport: return TR("护照号");
        case pw::RedactEmail: return TR("邮箱");
        case pw::RedactAddress: return TR("地址");
        default: return QString();
    }
}

// "手机号 3、邮箱 1" 这种按类型拆开的摘要；没有命中的类型不出现
inline QString redactKindSummary(const pw::RedactReport& report) {
    QStringList parts;
    if (report.phone > 0) parts << TR("%1 %2").arg(redactKindName(pw::RedactPhone)).arg(report.phone);
    if (report.idCard > 0) parts << TR("%1 %2").arg(redactKindName(pw::RedactIdCard)).arg(report.idCard);
    if (report.bankCard > 0) parts << TR("%1 %2").arg(redactKindName(pw::RedactBankCard)).arg(report.bankCard);
    if (report.passport > 0) parts << TR("%1 %2").arg(redactKindName(pw::RedactPassport)).arg(report.passport);
    if (report.email > 0) parts << TR("%1 %2").arg(redactKindName(pw::RedactEmail)).arg(report.email);
    if (report.address > 0) parts << TR("%1 %2").arg(redactKindName(pw::RedactAddress)).arg(report.address);
    return parts.join(TR("、"));
}

// 在后台线程跑一次耗时操作，同时把窗口里的进度条切到"忙碌"动画（0,0）。
// 结束回调在 GUI 线程里执行，带回 core 的 Status；调用方自己把结果写进彩色统计行。
// 注意：任务没跑完时窗口被销毁也不会崩——watcher 挂在 owner 上，连接随窗口一起断，
// 后台任务持有自己的 backend shared_ptr，跑完就结束。
inline void runWithProgress(QObject* owner, QProgressBar* bar, QLabel* status,
                            const QString& runningText, std::function<pw::Status()> task,
                            std::function<void(const pw::Status&)> finished) {
    if (bar != nullptr) {
        bar->setRange(0, 0);   // 0,0 = 不确定进度，进度条自己来回跑
        bar->setValue(0);
    }
    if (status != nullptr) status->setText(QStringLiteral("<b>%1</b>").arg(runningText));

    auto* watcher = new QFutureWatcher<pw::Status>(owner);
    QObject::connect(watcher, &QFutureWatcher<pw::Status>::finished, owner,
                     [watcher, bar, finished]() {
                         const pw::Status st = watcher->result();
                         watcher->deleteLater();
                         if (bar != nullptr) {
                             bar->setRange(0, 100);
                             // 失败时不留一个满格进度条误导人
                             bar->setValue(st.ok() ? 100 : 0);
                         }
                         if (finished) finished(st);
                     });
    watcher->setFuture(QtConcurrent::run(std::move(task)));
}
