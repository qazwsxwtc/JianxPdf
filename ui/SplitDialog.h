#pragma once

#include <QDialog>
#include <QString>
#include <memory>

#include "jianxpdf/pdf_backend.hpp"

class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;

// 拆分 PDF：每 N 页一个文件，输出到指定目录。
// 点「开始拆分」后在本窗口显示进度条，完成时给出彩色统计（成功蓝/失败红/跳过绿）。
class SplitDialog : public QDialog {
    Q_OBJECT

public:
    SplitDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                QWidget* parent = nullptr);

signals:
    void logMessage(const QString& text);

private slots:
    void pickOutputDir();
    void startSplit();

private:
    void setBusy(bool busy);

    std::shared_ptr<pw::IPdfBackend> backend_;
    QString source_;

    QSpinBox* pagesPerFile_ = nullptr;
    QLineEdit* outDir_ = nullptr;
    QLabel* summary_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QLabel* status_ = nullptr;
    QPushButton* startBtn_ = nullptr;
    bool busy_ = false;
};
