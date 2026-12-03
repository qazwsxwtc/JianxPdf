#pragma once

#include <QDialog>
#include <QString>
#include <QStringList>
#include <memory>

#include "jianxpdf/pdf_backend.hpp"

class QLabel;
class QListWidget;
class QLineEdit;
class QProgressBar;
class QPushButton;

// 合并前的文件选择窗口：列表就是最终的拼接顺序，不需要的从列表里移除。
// 「开始合并」后在本窗口显示进度条，完成时给出彩色统计（成功蓝/失败红/跳过绿）。
class MergeDialog : public QDialog {
    Q_OBJECT

public:
    // candidates 一般来自主窗口"待处理文件"里已有的 PDF；空也可以，进去再添加
    MergeDialog(const QStringList& candidates, std::shared_ptr<pw::IPdfBackend> backend,
                QWidget* parent = nullptr);

    QStringList files() const;      // 按拼接顺序
    QString outputPath() const;

signals:
    void logMessage(const QString& text);

private slots:
    void addFiles();
    void removeSelected();
    void moveUp();
    void moveDown();
    void pickOutput();
    void startMerge();

private:
    void appendFile(const QString& path);
    QString suggestOutput() const;
    void setBusy(bool busy);

    std::shared_ptr<pw::IPdfBackend> backend_;
    QListWidget* list_ = nullptr;
    QLineEdit* output_ = nullptr;
    QWidget* fileButtons_ = nullptr;
    QLabel* summary_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QLabel* status_ = nullptr;
    QPushButton* mergeBtn_ = nullptr;
    bool busy_ = false;
};
