#pragma once

#include <QDialog>
#include <QString>
#include <memory>

#include "jianxpdf/pdf_backend.hpp"
#include "jianxpdf/signature.hpp"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;

// 「数字签名…」窗口：用 .pfx/.p12 证书给 PDF 追加一条 PKCS#7 数字签名，
// 并列出文档里已有的签名逐条校验（摘要是否被改过、证书是否受信）。
//
// 签名不是画图章：它把签名时刻的文件字节全部签进去，之后改一个字节就验不过。
// 所以产物一律另存为新文件，源文件不动；对已签名的文档再签是增量追加，旧签名仍然有效。
class SignatureDialog : public QDialog {
    Q_OBJECT

public:
    SignatureDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                    QWidget* parent = nullptr);

signals:
    void logMessage(const QString& text);

private slots:
    void browsePfx();
    void loadCertificate();
    void browseOutput();
    void signNow();
    void verifyNow();

private:
    void setBusy(bool busy);
    void showCertificate(const pw::CertificateInfo& info);
    QString placementKey() const;

    std::shared_ptr<pw::IPdfBackend> backend_;
    QString source_;
    int pageCount_ = 0;

    QLineEdit* pfxPath_ = nullptr;
    QLineEdit* pfxPassword_ = nullptr;
    QLabel* certInfo_ = nullptr;
    QPushButton* loadCertBtn_ = nullptr;

    QLineEdit* displayName_ = nullptr;
    QLineEdit* reason_ = nullptr;
    QLineEdit* location_ = nullptr;
    QLineEdit* contact_ = nullptr;

    QSpinBox* pageSpin_ = nullptr;
    QComboBox* placement_ = nullptr;
    QCheckBox* certify_ = nullptr;

    QLineEdit* outputPath_ = nullptr;
    QPushButton* signBtn_ = nullptr;
    QPushButton* verifyBtn_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QLabel* status_ = nullptr;
    QPlainTextEdit* list_ = nullptr;

    bool busy_ = false;
    bool certLoaded_ = false;
};
