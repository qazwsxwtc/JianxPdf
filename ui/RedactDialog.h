#pragma once

#include <memory>

#include <QDialog>
#include <QString>

#include <jianxpdf/pdf_backend.hpp>

class QCheckBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;

// 「红敏脱敏」单文件窗口：勾选要盖的类型（至少一类，可多选）→ 扫描文字层 →
// 命中处把原文字从内容流里真删除，再压黑块，另存为新文件。
// 只认文字层：扫描件 / 图片型 PDF 请先做「OCR 文字识别」。
class RedactDialog : public QDialog {
    Q_OBJECT

public:
    RedactDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                 QWidget* parent = nullptr);

signals:
    void logMessage(const QString& text);

protected:
    // 任务没跑完不允许关窗，后台回调还要往这个窗口写状态
    void reject() override;

private:
    void browseOutput();
    void startRedact();
    void setBusy(bool busy);
    unsigned selectedKinds() const;

    std::shared_ptr<pw::IPdfBackend> backend_;
    QString source_;

    QCheckBox* phone_ = nullptr;
    QCheckBox* idCard_ = nullptr;
    QCheckBox* bankCard_ = nullptr;
    QCheckBox* passport_ = nullptr;
    QCheckBox* email_ = nullptr;
    QCheckBox* address_ = nullptr;
    QLineEdit* output_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QLabel* status_ = nullptr;
    QPushButton* startBtn_ = nullptr;
    bool busy_ = false;
};
