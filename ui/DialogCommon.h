#pragma once

#include <functional>

#include <QFileInfo>
#include <QFutureWatcher>
#include <QLabel>
#include <QObject>
#include <QProgressBar>
#include <QString>
#include <QStringList>
#include <QtConcurrent/QtConcurrentRun>

#include "I18nUi.h"
#include "pdfword/redact.hpp"
#include "pdfword/result.hpp"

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
