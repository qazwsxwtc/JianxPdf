#include "RedactDialog.h"
#include "I18nUi.h"

#include <string>

#include <QCheckBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include "DialogCommon.h"
#include "jianxpdf/path_util.hpp"

RedactDialog::RedactDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                           QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source) {
    setWindowTitle(TR("红敏脱敏 — %1").arg(QFileInfo(source_).fileName()));

    auto* root = new QVBoxLayout(this);

    auto* intro = new QLabel(
        TR("按勾选的类型扫描 PDF 的文字层，命中处把原文字真正从内容里删除并压黑块，"
           "另存为新文件（源文件不动）。"),
        this);
    intro->setWordWrap(true);
    intro->setFixedWidth(610);
    root->addWidget(intro);

    root->addWidget(new QLabel(TR("要脱敏的信息（至少选一类，可多选）："), this));

    auto* grid = new QGridLayout();
    phone_ = new QCheckBox(TR("手机号"), this);
    idCard_ = new QCheckBox(TR("身份证号"), this);
    bankCard_ = new QCheckBox(TR("银行卡号"), this);
    passport_ = new QCheckBox(TR("护照号"), this);
    email_ = new QCheckBox(TR("邮箱"), this);
    address_ = new QCheckBox(TR("地址"), this);
    phone_->setObjectName(QStringLiteral("redactPhoneCheck"));
    idCard_->setObjectName(QStringLiteral("redactIdCardCheck"));
    bankCard_->setObjectName(QStringLiteral("redactBankCardCheck"));
    passport_->setObjectName(QStringLiteral("redactPassportCheck"));
    email_->setObjectName(QStringLiteral("redactEmailCheck"));
    address_->setObjectName(QStringLiteral("redactAddressCheck"));
    phone_->setChecked(true);
    idCard_->setChecked(true);
    bankCard_->setChecked(true);
    passport_->setChecked(true);
    email_->setChecked(true);
    address_->setChecked(true);
    grid->addWidget(phone_, 0, 0);
    grid->addWidget(idCard_, 0, 1);
    grid->addWidget(bankCard_, 1, 0);
    grid->addWidget(passport_, 1, 1);
    grid->addWidget(email_, 2, 0);
    grid->addWidget(address_, 2, 1);
    root->addLayout(grid);

    auto* hint = new QLabel(
        TR("地址按“省 / 市 / 区县 + 路 / 街 / 号”的结构识别，可能有个别误判；"
           "扫描件 / 图片型 PDF 请先用「OCR 文字识别」生成文字层。"
           "只处理页面文字层，批注、表单值、附件和元数据不在此列。"),
        this);
    hint->setWordWrap(true);
    hint->setFixedWidth(610);
    hint->setStyleSheet(QStringLiteral("color:#666;"));
    root->addWidget(hint);

    auto* form = new QFormLayout();
    auto* outRow = new QHBoxLayout();
    output_ = new QLineEdit(suggestPdfOutput(source_, TR("_脱敏")), this);
    output_->setObjectName(QStringLiteral("redactOutput"));
    output_->setMaximumWidth(520);
    auto* browse = new QPushButton(TR("浏览…"), this);
    outRow->addWidget(output_, 1);
    outRow->addWidget(browse);
    form->addRow(TR("输出文件"), outRow);
    root->addLayout(form);

    progress_ = new QProgressBar(this);
    progress_->setObjectName(QStringLiteral("redactProgress"));
    progress_->setRange(0, 1);
    progress_->setValue(0);
    root->addWidget(progress_);

    status_ = new QLabel(TR("就绪"), this);
    status_->setObjectName(QStringLiteral("redactStatus"));
    root->addWidget(status_);

    auto* btnRow = new QHBoxLayout();
    auto* closeBtn = new QPushButton(TR("关闭"), this);
    startBtn_ = new QPushButton(TR("开始脱敏"), this);
    startBtn_->setObjectName(QStringLiteral("redactStartButton"));
    startBtn_->setDefault(true);
    btnRow->addWidget(closeBtn);
    btnRow->addStretch(1);
    btnRow->addWidget(startBtn_);
    root->addLayout(btnRow);

    connect(browse, &QPushButton::clicked, this, &RedactDialog::browseOutput);
    connect(startBtn_, &QPushButton::clicked, this, &RedactDialog::startRedact);
    connect(closeBtn, &QPushButton::clicked, this, &RedactDialog::reject);

}

void RedactDialog::reject() {
    if (busy_) {
        status_->setText(TR("正在脱敏，请等这一轮结束再关闭窗口"));
        return;
    }
    QDialog::reject();
}

void RedactDialog::browseOutput() {
    const QString out = QFileDialog::getSaveFileName(this, TR("脱敏输出"), output_->text(),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (!out.isEmpty()) output_->setText(out);
}

unsigned RedactDialog::selectedKinds() const {
    unsigned kinds = 0;
    if (phone_->isChecked()) kinds |= pw::RedactPhone;
    if (idCard_->isChecked()) kinds |= pw::RedactIdCard;
    if (bankCard_->isChecked()) kinds |= pw::RedactBankCard;
    if (passport_->isChecked()) kinds |= pw::RedactPassport;
    if (email_->isChecked()) kinds |= pw::RedactEmail;
    if (address_->isChecked()) kinds |= pw::RedactAddress;
    return kinds;
}

void RedactDialog::setBusy(bool busy) {
    busy_ = busy;
    phone_->setEnabled(!busy);
    idCard_->setEnabled(!busy);
    bankCard_->setEnabled(!busy);
    passport_->setEnabled(!busy);
    email_->setEnabled(!busy);
    address_->setEnabled(!busy);
    output_->setEnabled(!busy);
    startBtn_->setEnabled(!busy);
    progress_->setRange(0, busy ? 0 : 1);
    progress_->setValue(0);
}

void RedactDialog::startRedact() {
    if (busy_) return;

    const unsigned kinds = selectedKinds();
    if (kinds == 0) {
        QMessageBox::information(this, TR("红敏脱敏"),
                                 TR("至少勾选一种要脱敏的信息类型。"));
        return;
    }
    const QString out = output_->text().trimmed();
    if (out.isEmpty()) {
        QMessageBox::information(this, TR("红敏脱敏"), TR("请先指定输出文件路径。"));
        return;
    }

    setBusy(true);
    status_->setText(QStringLiteral("<b>%1</b>").arg(TR("脱敏中…")));
    emit logMessage(TR("红敏脱敏开始：%1").arg(QFileInfo(source_).fileName()));

    // shared_ptr 拷进后台任务：窗口先关掉也不会踩空指针
    auto backend = backend_;
    const std::string src = source_.toUtf8().toStdString();
    const std::string dst = out.toUtf8().toStdString();
    auto report = std::make_shared<pw::RedactReport>();

    auto* watcher = new QFutureWatcher<pw::Status>(this);
    connect(watcher, &QFutureWatcher<pw::Status>::finished, this,
            [this, watcher, report, out] {
                const pw::Status st = watcher->result();
                watcher->deleteLater();
                setBusy(false);

                if (!st.ok()) {
                    status_->setText(TR("脱敏失败"));
                    QMessageBox::warning(this, TR("红敏脱敏失败"),
                                         QString::fromStdString(st.toString()));
                    emit logMessage(TR("红敏脱敏失败: ")
                                    + QString::fromStdString(st.message()));
                    return;
                }
                if (report->total == 0) {
                    status_->setText(TR("未发现所选类型的敏感信息"));
                    QMessageBox::information(
                        this, TR("红敏脱敏"),
                        TR("没有检测到所选类型的敏感信息，未生成文件。"));
                    emit logMessage(TR("未发现需要脱敏的内容：%1")
                                        .arg(QFileInfo(source_).fileName()));
                    return;
                }

                const QString summary = redactKindSummary(*report);
                status_->setText(QStringLiteral("<b><span style=\"color:#2E7D32;\">%1</span></b>")
                                     .arg(TR("脱敏完成：共 %1 处").arg(report->total)));
                emit logMessage(TR("已脱敏 %1 处（%2）-> %3")
                                    .arg(report->total)
                                    .arg(summary)
                                    .arg(out));
                QMessageBox::information(
                    this, TR("红敏脱敏完成"),
                    TR("完成：共 %1 处（%2）。\n输出：%3")
                        .arg(report->total)
                        .arg(summary)
                        .arg(out));
            });

    watcher->setFuture(QtConcurrent::run([backend, src, dst, kinds, report] {
        pw::RedactOptions opt;
        opt.kinds = kinds;
        return backend->redactSensitive(pw::fsPath(src), pw::fsPath(dst), opt, std::string(),
                                        report.get());
    }));
}

