#include "SignatureDialog.h"
#include "I18nUi.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include "DialogCommon.h"
#include "jianxpdf/path_util.hpp"

namespace {

// 下拉开序和 pw::SignaturePlacement 一一对应（Custom 不出现在下拉里）
const pw::SignaturePlacement kPlacements[] = {
    pw::SignaturePlacement::BottomRight, pw::SignaturePlacement::BottomLeft,
    pw::SignaturePlacement::TopRight,    pw::SignaturePlacement::TopLeft,
    pw::SignaturePlacement::Invisible,
};

QString certSummaryHtml(const pw::CertificateInfo& info) {
    QString html = QStringLiteral("<b>%1</b><br/>").arg(QString::fromStdString(info.commonName));
    const QStringList rows{
        TR("主体：%1").arg(QString::fromStdString(info.subject)),
        TR("颁发者：%1").arg(QString::fromStdString(info.issuer)),
        TR("序列号：%1").arg(QString::fromStdString(info.serial)),
        TR("有效期：%1 至 %2").arg(QString::fromStdString(info.notBefore),
                                     QString::fromStdString(info.notAfter)),
    };
    html += rows.join(QStringLiteral("<br/>"));
    if (info.keyBits > 0) html += QStringLiteral("<br/>") + TR("密钥：RSA %1 位").arg(info.keyBits);
    if (info.selfSigned) {
        html += QStringLiteral("<br/><span style=\"color:#EF6C00;\">%1</span>")
                    .arg(TR("自签证书：只能证明「文件没被改动」，不能证明「签字人是谁」。"));;
    }
    if (info.expired) {
        html += QStringLiteral("<br/><span style=\"color:#C62828;\">%1</span>")
                    .arg(TR("证书不在有效期内，签名会被阅读器标为无效。"));
    }
    return html;
}

}  // namespace

SignatureDialog::SignatureDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                                 QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source) {
    setWindowTitle(TR("数字签名 — %1").arg(QFileInfo(source_).fileName()));
    resize(680, 640);

    auto* root = new QVBoxLayout(this);
    root->addWidget(new QLabel(TR("源文件：%1").arg(source_), this));

    std::string why;
    if (!pw::signatureAvailable(&why)) {
        auto* warn = new QLabel(TR("当前构建不带签名能力：%1").arg(QString::fromStdString(why)), this);
        warn->setWordWrap(true);
        warn->setStyleSheet(QStringLiteral("color:#C62828;"));
        root->addWidget(warn);
    }

    // ---- 证书 ----
    auto* certBox = new QGroupBox(TR("签名证书（.pfx / .p12）"), this);
    auto* certLayout = new QVBoxLayout(certBox);
    auto* pfxRow = new QHBoxLayout();
    pfxPath_ = new QLineEdit(certBox);
    pfxPath_->setObjectName(QStringLiteral("pfxPath"));
    pfxPath_->setPlaceholderText(TR("选择导出的证书文件"));
    auto* pfxBrowse = new QPushButton(TR("浏览…"), certBox);
    pfxBrowse->setObjectName(QStringLiteral("pfxBrowse"));
    pfxRow->addWidget(pfxPath_, 1);
    pfxRow->addWidget(pfxBrowse);
    certLayout->addLayout(pfxRow);

    auto* pwdRow = new QHBoxLayout();
    pfxPassword_ = new QLineEdit(certBox);
    pfxPassword_->setObjectName(QStringLiteral("pfxPassword"));
    pfxPassword_->setEchoMode(QLineEdit::Password);
    pfxPassword_->setPlaceholderText(TR("证书密码（没设密码就留空）"));
    loadCertBtn_ = new QPushButton(TR("读取证书"), certBox);
    loadCertBtn_->setObjectName(QStringLiteral("loadCertButton"));
    pwdRow->addWidget(pfxPassword_, 1);
    pwdRow->addWidget(loadCertBtn_);
    certLayout->addLayout(pwdRow);

    certInfo_ = new QLabel(TR("选好证书后点「读取证书」先看清楚再签。"), certBox);
    certInfo_->setObjectName(QStringLiteral("certInfo"));
    certInfo_->setWordWrap(true);
    certInfo_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    certLayout->addWidget(certInfo_);
    root->addWidget(certBox);

    // ---- 签名信息 ----
    auto* infoBox = new QGroupBox(TR("签名信息（写进签名字典，阅读器里能看到）"), this);
    auto* form = new QFormLayout(infoBox);
    displayName_ = new QLineEdit(infoBox);
    displayName_->setObjectName(QStringLiteral("signName"));
    displayName_->setPlaceholderText(TR("留空则用证书 CN"));
    reason_ = new QLineEdit(infoBox);
    reason_->setObjectName(QStringLiteral("signReason"));
    reason_->setPlaceholderText(TR("例如：确认合同内容"));
    location_ = new QLineEdit(infoBox);
    location_->setObjectName(QStringLiteral("signLocation"));
    location_->setPlaceholderText(TR("例如：武汉"));
    contact_ = new QLineEdit(infoBox);
    contact_->setObjectName(QStringLiteral("signContact"));
    contact_->setPlaceholderText(TR("邮箱或电话，可留空"));
    form->addRow(TR("显示名"), displayName_);
    form->addRow(TR("签署原因"), reason_);
    form->addRow(TR("签署地点"), location_);
    form->addRow(TR("联系方式"), contact_);
    root->addWidget(infoBox);

    // ---- 落款位置 ----
    auto* posBox = new QGroupBox(TR("落款"), this);
    auto* posRow = new QHBoxLayout(posBox);
    pageSpin_ = new QSpinBox(posBox);
    pageSpin_->setObjectName(QStringLiteral("signPage"));
    pageSpin_->setRange(1, 1);
    pageSpin_->setValue(1);
    placement_ = new QComboBox(posBox);
    placement_->setObjectName(QStringLiteral("signPlacement"));
    placement_->addItem(TR("右下角"));
    placement_->addItem(TR("左下角"));
    placement_->addItem(TR("右上角"));
    placement_->addItem(TR("左上角"));
    placement_->addItem(TR("不可见签名"));
    certify_ = new QCheckBox(TR("认证签名（签完锁定，之后任何修改都会报“文档已被修改”）"), posBox);
    certify_->setObjectName(QStringLiteral("certifySignature"));
    posRow->addWidget(new QLabel(TR("页码"), posBox));
    posRow->addWidget(pageSpin_);
    posRow->addWidget(new QLabel(TR("位置"), posBox));
    posRow->addWidget(placement_);
    posRow->addWidget(certify_, 1);
    root->addWidget(posBox);

    // ---- 输出 ----
    auto* outRow = new QHBoxLayout();
    outputPath_ = new QLineEdit(this);
    outputPath_->setObjectName(QStringLiteral("signOutput"));
    outputPath_->setText(suggestPdfOutput(source_, TR("_已签名")));
    auto* outBrowse = new QPushButton(TR("另存为…"), this);
    outBrowse->setObjectName(QStringLiteral("signOutputBrowse"));
    outRow->addWidget(new QLabel(TR("输出"), this));
    outRow->addWidget(outputPath_, 1);
    outRow->addWidget(outBrowse);
    root->addLayout(outRow);

    auto* actRow = new QHBoxLayout();
    signBtn_ = new QPushButton(TR("签名并另存为"), this);
    signBtn_->setObjectName(QStringLiteral("signButton"));
    signBtn_->setDefault(true);
    verifyBtn_ = new QPushButton(TR("验证签名"), this);
    verifyBtn_->setObjectName(QStringLiteral("verifySignatureButton"));
    actRow->addWidget(signBtn_);
    actRow->addWidget(verifyBtn_);
    actRow->addStretch(1);
    root->addLayout(actRow);

    progress_ = new QProgressBar(this);
    progress_->setObjectName(QStringLiteral("signProgress"));
    progress_->setRange(0, 100);
    progress_->setValue(0);
    root->addWidget(progress_);

    status_ = new QLabel(TR("就绪"), this);
    status_->setObjectName(QStringLiteral("signStatus"));
    status_->setWordWrap(true);
    root->addWidget(status_);

    list_ = new QPlainTextEdit(this);
    list_->setObjectName(QStringLiteral("signatureList"));
    list_->setReadOnly(true);
    list_->setPlaceholderText(TR("点「验证签名」列出这份 PDF 里已有的签名和校验结论"));
    root->addWidget(list_, 1);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(pfxBrowse, &QPushButton::clicked, this, &SignatureDialog::browsePfx);
    connect(loadCertBtn_, &QPushButton::clicked, this, &SignatureDialog::loadCertificate);
    connect(outBrowse, &QPushButton::clicked, this, &SignatureDialog::browseOutput);
    connect(signBtn_, &QPushButton::clicked, this, &SignatureDialog::signNow);
    connect(verifyBtn_, &QPushButton::clicked, this, &SignatureDialog::verifyNow);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);

    // 页数用后端打开一次拿到，页码下拉才不会让人选到不存在的页
    auto opened = backend_->open(pw::fsPath(source_.toUtf8().toStdString()));
    if (opened.ok() && opened.value() != nullptr) {
        pageCount_ = opened.value()->info().pageCount;
        if (pageCount_ > 0) pageSpin_->setRange(1, pageCount_);
    }
    signBtn_->setEnabled(pw::signatureAvailable(nullptr) && pageCount_ > 0);
}

QString SignatureDialog::placementKey() const {
    const int idx = placement_->currentIndex();
    if (idx < 0 || idx >= static_cast<int>(sizeof(kPlacements) / sizeof(kPlacements[0]))) {
        return QStringLiteral("bottom-right");
    }
    switch (kPlacements[idx]) {
        case pw::SignaturePlacement::BottomLeft: return QStringLiteral("bottom-left");
        case pw::SignaturePlacement::TopRight: return QStringLiteral("top-right");
        case pw::SignaturePlacement::TopLeft: return QStringLiteral("top-left");
        case pw::SignaturePlacement::Invisible: return QStringLiteral("invisible");
        default: return QStringLiteral("bottom-right");
    }
}

void SignatureDialog::setBusy(bool busy) {
    busy_ = busy;
    pfxPath_->setEnabled(!busy);
    pfxPassword_->setEnabled(!busy);
    loadCertBtn_->setEnabled(!busy);
    displayName_->setEnabled(!busy);
    reason_->setEnabled(!busy);
    location_->setEnabled(!busy);
    contact_->setEnabled(!busy);
    pageSpin_->setEnabled(!busy);
    placement_->setEnabled(!busy);
    certify_->setEnabled(!busy);
    outputPath_->setEnabled(!busy);
    signBtn_->setEnabled(!busy && pw::signatureAvailable(nullptr) && pageCount_ > 0);
    verifyBtn_->setEnabled(!busy);
}

void SignatureDialog::browsePfx() {
    const QString path = QFileDialog::getOpenFileName(
        this, TR("选择证书"), QFileInfo(pfxPath_->text()).absolutePath(),
        TR("PKCS#12 证书 (*.pfx *.p12);;所有文件 (*.*)"));
    if (path.isEmpty()) return;
    pfxPath_->setText(path);
    certLoaded_ = false;
    loadCertificate();  // 选完就试着读，省一次点击
}

void SignatureDialog::loadCertificate() {
    if (busy_) return;
    const QString path = pfxPath_->text().trimmed();
    if (path.isEmpty()) {
        QMessageBox::information(this, TR("需要证书"), TR("先选一个 .pfx / .p12 证书文件"));
        return;
    }
    const auto result = pw::readCertificate(pw::fsPath(path.toUtf8().toStdString()),
                                            pfxPassword_->text().toStdString());
    if (!result.ok()) {
        certLoaded_ = false;
        certInfo_->setText(QStringLiteral("<span style=\"color:#C62828;\">%1</span>")
                               .arg(QString::fromStdString(result.message())));
        emit logMessage(TR("读取证书失败: ") + QString::fromStdString(result.message()));
        return;
    }
    certLoaded_ = true;
    const pw::CertificateInfo info = result.value();
    showCertificate(info);
    if (displayName_->text().trimmed().isEmpty()) {
        displayName_->setText(QString::fromStdString(info.commonName));
    }
    emit logMessage(TR("已读取证书: ") + QString::fromStdString(info.commonName));
}

void SignatureDialog::showCertificate(const pw::CertificateInfo& info) {
    certInfo_->setText(certSummaryHtml(info));
}

void SignatureDialog::browseOutput() {
    const QString out = QFileDialog::getSaveFileName(
        this, TR("签名输出"), outputPath_->text().isEmpty()
                                  ? suggestPdfOutput(source_, TR("_已签名"))
                                  : outputPath_->text(),
        QStringLiteral("PDF (*.pdf)"));
    if (!out.isEmpty()) outputPath_->setText(out);
}

void SignatureDialog::signNow() {
    if (busy_) return;
    std::string why;
    if (!pw::signatureAvailable(&why)) {
        QMessageBox::warning(this, TR("签名不可用"), QString::fromStdString(why));
        return;
    }
    const QString pfx = pfxPath_->text().trimmed();
    if (pfx.isEmpty()) {
        QMessageBox::information(this, TR("需要证书"), TR("先选一个 .pfx / .p12 证书文件"));
        return;
    }
    if (!certLoaded_) {
        // 还没读过证书就签：先读一次，密码错在这里就拦住，不会产出半成品
        const auto probe = pw::readCertificate(pw::fsPath(pfx.toUtf8().toStdString()),
                                               pfxPassword_->text().toStdString());
        if (!probe.ok()) {
            QMessageBox::warning(this, TR("证书打不开"), QString::fromStdString(probe.message()));
            return;
        }
        certLoaded_ = true;
        showCertificate(probe.value());
        if (displayName_->text().trimmed().isEmpty()) {
            displayName_->setText(QString::fromStdString(probe.value().commonName));
        }
        if (probe.value().expired && QMessageBox::question(
                this, TR("证书已过期"),
                TR("这张证书不在有效期内，签出来的文件会被阅读器标为“签名无效”。仍要继续吗？"))
                != QMessageBox::Yes) {
            return;
        }
    }
    const QString out = outputPath_->text().trimmed();
    if (out.isEmpty()) {
        QMessageBox::information(this, TR("需要输出路径"), TR("指定签名后的另存位置"));
        return;
    }
    if (QFileInfo(out) == QFileInfo(source_)) {
        QMessageBox::warning(this, TR("不能覆盖源文件"),
                             TR("签名结果必须另存为新文件：签名会把整个文件签进去，"
                                "覆盖源文件等于破坏原文档。"));
        return;
    }

    const int idx = placement_->currentIndex();
    pw::SignRequest request;
    request.pfxPath = pw::fsPath(pfx.toUtf8().toStdString());
    request.pfxPassword = pfxPassword_->text().toStdString();
    request.displayName = displayName_->text().trimmed().toStdString();
    request.reason = reason_->text().toStdString();
    request.location = location_->text().toStdString();
    request.contactInfo = contact_->text().toStdString();
    request.page = pageSpin_->value() - 1;
    request.certify = certify_->isChecked();
    request.placement = (idx >= 0 && idx < static_cast<int>(sizeof(kPlacements) / sizeof(kPlacements[0])))
                            ? kPlacements[idx]
                            : pw::SignaturePlacement::BottomRight;

    const auto srcPath = pw::fsPath(source_.toUtf8().toStdString());
    const auto outPath = pw::fsPath(out.toUtf8().toStdString());
    const QString placement = placementKey();

    setBusy(true);
    runWithProgress(
        this, progress_, status_, TR("签名中…"),
        [srcPath, outPath, request] { return pw::signPdf(srcPath, outPath, request); },
        [this, out, placement](const pw::Status& st) {
            setBusy(false);
            if (!st.ok()) {
                status_->setText(resultSummaryHtml(0, 1, 0));
                QMessageBox::warning(this, TR("签名失败"), QString::fromStdString(st.toString()));
                emit logMessage(TR("签名失败: ") + QString::fromStdString(st.toString()));
                return;
            }
            status_->setText(resultSummaryHtml(1, 0, 0));
            emit logMessage(TR("已签名（%1）-> %2").arg(placement, out));
            // 签完立刻自检一遍，让人当场看到"摘要通过"
            verifyNow();
        });
}

void SignatureDialog::verifyNow() {
    if (busy_) return;
    // 默认校验输出文件（签完自检时就是刚签的那个）；没填输出就校验源文件
    QString target = outputPath_->text().trimmed();
    if (target.isEmpty() || !QFileInfo::exists(target)) target = source_;

    const auto path = pw::fsPath(target.toUtf8().toStdString());
    setBusy(true);
    list_->clear();
    status_->setText(QStringLiteral("<b>%1</b>").arg(TR("校验中…")));
    progress_->setRange(0, 0);
    auto* watcher = new QFutureWatcher<pw::Result<std::vector<pw::SignatureInfo>>>(this);
    connect(watcher, &QFutureWatcher<pw::Result<std::vector<pw::SignatureInfo>>>::finished, this,
            [this, watcher, target]() {
                const auto result = watcher->result();
                watcher->deleteLater();
                progress_->setRange(0, 100);
                setBusy(false);
                if (!result.ok()) {
                    progress_->setValue(0);
                    status_->setText(resultSummaryHtml(0, 1, 0));
                    QMessageBox::warning(this, TR("校验失败"),
                                         QString::fromStdString(result.message()));
                    return;
                }
                const auto& items = result.value();
                if (items.empty()) {
                    progress_->setValue(100);
                    status_->setText(TR("这份文件里没有签名域：%1").arg(QFileInfo(target).fileName()));
                    list_->setPlainText(TR("没有找到任何签名域。"));
                    return;
                }
                int okCount = 0;
                int broken = 0;
                QString text;
                for (size_t i = 0; i < items.size(); ++i) {
                    const pw::SignatureInfo& s = items[i];
                    const bool good = s.hasSignature && s.digestOk;
                    if (good) {
                        ++okCount;
                    } else {
                        ++broken;
                    }
                    text += TR("[%1] %2 · 第 %3 页 · %4")
                                .arg(i + 1)
                                .arg(QString::fromStdString(s.fieldName.empty()
                                                                ? std::string("Signature")
                                                                : s.fieldName))
                                .arg(s.page > 0 ? QString::number(s.page) : TR("无"))
                                .arg(good ? TR("摘要通过") : TR("摘要不通过"));
                    text += QLatin1Char('\n');
                    if (!s.signerName.empty()) {
                        text += TR("    签名人: %1").arg(QString::fromStdString(s.signerName)) +
                                QLatin1Char('\n');
                    }
                    if (!s.distinguishedName.empty()) {
                        text += TR("    证书主体: %1").arg(QString::fromStdString(s.distinguishedName)) +
                                QLatin1Char('\n');
                    }
                    if (!s.signedAt.empty()) {
                        text += TR("    签名时间: %1").arg(QString::fromStdString(s.signedAt)) +
                                QLatin1Char('\n');
                    }
                    if (!s.reason.empty() || !s.location.empty()) {
                        text += TR("    原因/地点: %1 / %2")
                                    .arg(QString::fromStdString(s.reason),
                                         QString::fromStdString(s.location)) +
                                QLatin1Char('\n');
                    }
                    QString trust = TR("不受信任");
                    if (s.certificateTrusted) {
                        trust = TR("受信任");
                    } else if (s.selfSigned) {
                        trust = TR("自签证书");
                    }
                    if (!s.certNotAfter.empty()) {
                        trust += TR("（有效期至 %1）").arg(QString::fromStdString(s.certNotAfter));
                    }
                    text += TR("    证书: %1").arg(trust) + QLatin1Char('\n');
                    text += (s.coversWholeDocument
                                 ? TR("    范围: 覆盖整个文件（签字之后没再改过）")
                                 : TR("    范围: 只覆盖签名时的版本（之后有人追加了内容）")) +
                            QLatin1Char('\n');
                    if (!s.issue.empty()) {
                        text += TR("    问题: %1").arg(QString::fromStdString(s.issue)) +
                                QLatin1Char('\n');
                    }
                    text += QLatin1Char('\n');
                }
                list_->setPlainText(text);
                progress_->setValue(100);
                status_->setText(resultSummaryHtml(okCount, broken, 0, TR("校验完成：")));
                emit logMessage(TR("签名校验：%1 条通过，%2 条不通过（%3）")
                                    .arg(okCount)
                                    .arg(broken)
                                    .arg(target));
            });
    watcher->setFuture(QtConcurrent::run([path] { return pw::verifySignatures(path); }));
}
