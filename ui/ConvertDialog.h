#pragma once

#include <QDialog>
#include <QHash>
#include <QString>
#include <QStringList>
#include <memory>

namespace pw {
class JobQueue;
}

class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QTimer;
class QWidget;
class DropListWidget;

// 转换窗口：待转换文件列表（可直接把文件拖进来添加）+ 目标格式 + 输出目录 + 转换进度。
//
// 点「开始转换」后文件提交给 core 的 JobQueue，窗口留在原地显示进度：
// core 的进度回调只有一个监听者（主窗口用它写日志），所以这里不抢监听，
// 而是用定时器轮询 JobQueue::snapshot() 里本窗口自己那几个任务的状态。
// 转换未跑完不允许关窗（与批量处理窗口一致），免得轮询回调落到已销毁的控件上。
class ConvertDialog : public QDialog {
    Q_OBJECT

public:
    ConvertDialog(const QStringList& files, std::shared_ptr<pw::JobQueue> jobs,
                  QWidget* parent = nullptr);

    QStringList files() const;
    QString target() const;        // "pdf" / "docx"
    QString outputDir() const;     // 空 = 与源文件同目录
    QString pdfPassword() const;

protected:
    // 转换进行中先拦住关闭：要么等它跑完，要么点「取消」
    void reject() override;

private:
    void pickFiles();
    void removeSelected();
    void clearFiles();
    // 拖入与「添加文件…」共用：按扩展名过滤、按绝对路径去重，然后刷新计数/摘要
    void addPaths(const QStringList& paths);
    void pickOutputDir();
    void refreshSummary();
    void startConversion();
    void cancelPending();
    // 定时器回调：汇总本窗口提交的任务，推进进度条；全部落定就收尾
    void pollJobs();
    void finishRun();
    void setBusy(bool busy);
    // 可入列的文档扩展名（小写、不带点），与主界面「添加文件…」保持一致
    static QStringList supportedExtensions();

    std::shared_ptr<pw::JobQueue> jobs_;

    DropListWidget* fileList_ = nullptr;
    QWidget* listButtons_ = nullptr;   // 添加/移除/清空三个按钮，转换时整组禁用
    QLabel* countLabel_ = nullptr;
    QLabel* officeNotice_ = nullptr;   // 无 LibreOffice 时顶部的红字提示
    QComboBox* target_ = nullptr;
    QLineEdit* outDir_ = nullptr;
    QLineEdit* password_ = nullptr;
    QLabel* summary_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QLabel* status_ = nullptr;
    QPushButton* startBtn_ = nullptr;
    QPushButton* cancelBtn_ = nullptr;
    QTimer* poll_ = nullptr;

    // 本窗口提交的任务：id -> 该任务最新百分比（失败/取消按 100 算，进度条才收得回去）
    QHash<int, int> jobPct_;
    bool running_ = false;
    int skipped_ = 0;      // 方向不匹配、提交时就没入队的文件数
    int okCount_ = 0;
    int failCount_ = 0;
    int cancelCount_ = 0;
};
