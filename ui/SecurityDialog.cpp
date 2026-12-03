#include "SecurityDialog.h"
#include "I18nUi.h"

#include <filesystem>

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

#include "DialogCommon.h"
#include "jianxpdf/path_util.hpp"

namespace {

// 权限位与 core 的 pw::Permission 一致
constexpr int kPermPrint = 1 << 2;
constexpr int kPermModify = 1 << 3;
constexpr int kPermCopy = 1 << 4;
constexpr int kPermAnnotate = 1 << 5;

}  // namespace

SecurityDialog::SecurityDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                               QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source) {
    setWindowTitle(TR("加密 / 解密 — %1").arg(QFileInfo(source_).fileName()));
    resize(560, 340);

    auto* root = new QVBoxLayout(this);
    root->addWidget(new QLabel(TR("加密：AES-128，按下面的权限位限制他人操作。"), this));
    root->addWidget(new QLabel(TR("解密：输入源文件当前的打开密码，另存为不加密的副本。"), this));

    auto* form = new QFormLayout();
    userPassword_ = new QLineEdit(this);
    ownerPassword_ = new QLineEdit(this);
    userPassword_->setObjectName(QStringLiteral("userPassword"));
    ownerPassword_->setObjectName(QStringLiteral("ownerPassword"));
    userPassword_->setEchoMode(QLineEdit::Password);
    ownerPassword_->setEchoMode(QLineEdit::Password);
    userPassword_->setPlaceholderText(TR("打开文档时要输入的密码"));
    ownerPassword_->setPlaceholderText(TR("留空则用打开密码代替"));
    form->addRow(TR("打开密码"), userPassword_);
    form->addRow(TR("所有者密码"), ownerPassword_);

    allowPrint_ = new QCheckBox(TR("允许打印"), this);
    allowCopy_ = new QCheckBox(TR("允许复制文本"), this);
    allowModify_ = new QCheckBox(TR("允许修改"), this);
    allowAnnotate_ = new QCheckBox(TR("允许批注"), this);
    allowPrint_->setChecked(true);
    allowCopy_->setChecked(true);
    auto* permRow = new QHBoxLayout();
    permRow->addWidget(allowPrint_);
    permRow->addWidget(allowCopy_);
    permRow->addWidget(allowModify_);
    permRow->addWidget(allowAnnotate_);
    form->addRow(TR("权限"), permRow);
    root->addLayout(form);

    auto* row = new QHBoxLayout();
    encryptBtn_ = new QPushButton(TR("加密另存为…"), this);
    decryptBtn_ = new QPushButton(TR("解密另存为…"), this);
    encryptBtn_->setObjectName(QStringLiteral("encryptButton"));
    decryptBtn_->setObjectName(QStringLiteral("decryptButton"));
    row->addWidget(encryptBtn_);
    row->addWidget(decryptBtn_);
    row->addStretch(1);
    root->addLayout(row);

    progress_ = new QProgressBar(this);
    progress_->setObjectName(QStringLiteral("securityProgress"));
    progress_->setRange(0, 100);
    progress_->setValue(0);
    root->addWidget(progress_);

    status_ = new QLabel(TR("就绪"), this);
    status_->setObjectName(QStringLiteral("securityStatus"));
    root->addWidget(status_);
    root->addStretch(1);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(encryptBtn_, &QPushButton::clicked, this, &SecurityDialog::encryptPdf);
    connect(decryptBtn_, &QPushButton::clicked, this, &SecurityDialog::decryptPdf);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

void SecurityDialog::setBusy(bool busy) {
    busy_ = busy;
    userPassword_->setEnabled(!busy);
    ownerPassword_->setEnabled(!busy);
    allowPrint_->setEnabled(!busy);
    allowCopy_->setEnabled(!busy);
    allowModify_->setEnabled(!busy);
    allowAnnotate_->setEnabled(!busy);
    encryptBtn_->setEnabled(!busy);
    decryptBtn_->setEnabled(!busy);
}

void SecurityDialog::encryptPdf() {
    if (busy_) return;
    const QString user = userPassword_->text();
    if (user.isEmpty() && ownerPassword_->text().isEmpty()) {
        QMessageBox::information(this, TR("需要密码"),
                                 TR("至少填一个打开密码或所有者密码"));
        return;
    }
    const QString out = QFileDialog::getSaveFileName(this, TR("加密输出"),
                                                     suggestPdfOutput(source_, TR("_加密")),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    int perms = 0;
    if (allowPrint_->isChecked()) perms |= kPermPrint;
    if (allowCopy_->isChecked()) perms |= kPermCopy;
    if (allowModify_->isChecked()) perms |= kPermModify;
    if (allowAnnotate_->isChecked()) perms |= kPermAnnotate;
    // 其余位（表单/装配/高清打印）按"与打印一致"给出，避免出现半开半闭的组合
    if (allowPrint_->isChecked()) perms |= (1 << 11);
    if (allowModify_->isChecked()) perms |= (1 << 8) | (1 << 10);

    auto backend = backend_;
    const auto srcPath = pw::fsPath(source_.toUtf8().toStdString());
    const auto outPath = pw::fsPath(out.toUtf8().toStdString());
    const std::string userPwd = user.toStdString();
    const std::string ownerPwd = ownerPassword_->text().toStdString();

    setBusy(true);
    runWithProgress(
        this, progress_, status_, TR("加密中…"),
        [backend, srcPath, outPath, userPwd, ownerPwd, perms] {
            return backend->encrypt(srcPath, outPath, userPwd, ownerPwd, perms);
        },
        [this, out](const pw::Status& st) {
            setBusy(false);
            if (!st.ok()) {
                status_->setText(resultSummaryHtml(0, 1, 0));
                QMessageBox::warning(this, TR("加密失败"), QString::fromStdString(st.toString()));
                emit logMessage(TR("加密失败: ") + QString::fromStdString(st.toString()));
                return;
            }
            status_->setText(resultSummaryHtml(1, 0, 0));
            emit logMessage(TR("已加密（AES-128）-> ") + out);
        });
}

void SecurityDialog::decryptPdf() {
    if (busy_) return;
    // 解密要读源文件，密码直接取窗口里的"打开密码"字段
    const QString pwd = userPassword_->text();
    if (pwd.isEmpty()) {
        QMessageBox::information(this, TR("需要密码"),
                                 TR("先在“打开密码”里填该 PDF 当前的密码"));
        return;
    }
    const QString out = QFileDialog::getSaveFileName(this, TR("解密输出"),
                                                     suggestPdfOutput(source_, TR("_解密")),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    auto backend = backend_;
    const auto srcPath = pw::fsPath(source_.toUtf8().toStdString());
    const auto outPath = pw::fsPath(out.toUtf8().toStdString());
    const std::string openPwd = pwd.toStdString();

    setBusy(true);
    runWithProgress(
        this, progress_, status_, TR("解密中…"),
        [backend, srcPath, outPath, openPwd] { return backend->decrypt(srcPath, outPath, openPwd); },
        [this, out](const pw::Status& st) {
            setBusy(false);
            if (!st.ok()) {
                status_->setText(resultSummaryHtml(0, 1, 0));
                QMessageBox::warning(this, TR("解密失败"), QString::fromStdString(st.toString()));
                emit logMessage(TR("解密失败: ") + QString::fromStdString(st.toString()));
                return;
            }
            status_->setText(resultSummaryHtml(1, 0, 0));
            emit logMessage(TR("已解密 -> ") + out);
        });
}
