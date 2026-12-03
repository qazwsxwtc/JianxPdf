#pragma once

#include <QDialog>
#include <QString>
#include <memory>

#include "jianxpdf/pdf_backend.hpp"

class QCheckBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;

// 「加密 / 解密…」窗口：AES-128 加密（可勾权限）与移除打开密码。
class SecurityDialog : public QDialog {
    Q_OBJECT

public:
    SecurityDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                   QWidget* parent = nullptr);

signals:
    void logMessage(const QString& text);

private slots:
    void encryptPdf();
    void decryptPdf();

private:
    void setBusy(bool busy);

    std::shared_ptr<pw::IPdfBackend> backend_;
    QString source_;

    QLineEdit* userPassword_ = nullptr;
    QLineEdit* ownerPassword_ = nullptr;
    QCheckBox* allowPrint_ = nullptr;
    QCheckBox* allowCopy_ = nullptr;
    QCheckBox* allowModify_ = nullptr;
    QCheckBox* allowAnnotate_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QLabel* status_ = nullptr;
    QPushButton* encryptBtn_ = nullptr;
    QPushButton* decryptBtn_ = nullptr;
    bool busy_ = false;
};
