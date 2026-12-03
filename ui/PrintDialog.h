#pragma once

#include <QDialog>
#include <QString>
#include <memory>
#include <vector>

#include "jianxpdf/pdf_backend.hpp"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPainter;
class QPrintPreviewWidget;
class QPushButton;
class QPrinter;
class QRadioButton;
class QSpinBox;

// 「打印」窗口：左边是本机打印机报上来的能力 + 本次打印参数，右边是实时预览。
//
// 这里刻意不走系统自带的「打印」对话框：纸张、方向、双面、颜色、分辨率这些能力
// 全部由 QPrinterInfo 从驱动里读出来，自己列表、自己校验，用户选完直接提交。
// 预览和真打印共用同一条绘制路径（drawPages），所以预览看到的就是打出来的样子。
//
// 渲染走 core 的 IPdfDocument::renderPage：按打印机 DPI 出位图，再按页面 pt 尺寸
// 画进纸张可打印区域；预览时自动把渲染长边压到 2000px 以内，避免整份文档预览太慢。
class PrintDialog : public QDialog {
    Q_OBJECT

public:
    // currentPage：预览里正在看的那一页（1 基），决定「当前页」这个选项的含义。
    // onlyPage > 0：只打这一页（从预览右键菜单进来时），其它参数仍可改。
    PrintDialog(std::shared_ptr<pw::IPdfDocument> doc, const QString& sourcePath, int currentPage,
                int onlyPage, QWidget* parent = nullptr);
    ~PrintDialog() override;

signals:
    void logMessage(const QString& text);

private:
    void buildUi();
    void fillPrinters();
    void fillCapabilities();
    void applySettingsToPrinter();
    // 界面上的选择 → 0 基页号列表；页码写错返回 false，并把原因填进 rangeError_
    bool collectPages(std::vector<int>* out);
    void updateSummary();
    void refreshPreview();
    void printNow();
    // 预览与真打印共用：把 pages 按当前缩放/旋转设置画到 printer 的纸张上
    void drawPages(QPainter* painter, QPrinter* printer, const std::vector<int>& pages);

    std::shared_ptr<pw::IPdfDocument> doc_;
    QString source_;
    int currentPage_ = 1;
    // 预览控件持有裸指针，析构时先删控件再删打印机
    QPrinter* printer_ = nullptr;
    QPrintPreviewWidget* preview_ = nullptr;

    QComboBox* printerCombo_ = nullptr;
    QLabel* stateLabel_ = nullptr;
    QLabel* capacityLabel_ = nullptr;
    QComboBox* paperCombo_ = nullptr;
    QComboBox* orientCombo_ = nullptr;
    QCheckBox* autoRotateBox_ = nullptr;
    QSpinBox* copiesSpin_ = nullptr;
    QComboBox* duplexCombo_ = nullptr;
    QComboBox* colorCombo_ = nullptr;
    QRadioButton* allPagesRadio_ = nullptr;
    QRadioButton* currentPageRadio_ = nullptr;
    QRadioButton* rangeRadio_ = nullptr;
    QLineEdit* rangeEdit_ = nullptr;
    QComboBox* scalingCombo_ = nullptr;
    QSpinBox* percentSpin_ = nullptr;
    QLabel* summaryLabel_ = nullptr;
    QPushButton* printBtn_ = nullptr;
    // 真打印期间保持驱动高 dpi；预览时临时降到 150dpi（只是坐标精度，纸张尺寸不变），
    // 预览窗口把整页缩到几百像素，按 600/1200dpi 出图纯属浪费还算力
    bool printing_ = false;

    QString rangeError_;
};
