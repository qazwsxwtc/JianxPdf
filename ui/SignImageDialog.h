#pragma once

#include <QDialog>
#include <QImage>
#include <QString>
#include <memory>

#include "jianxpdf/pdf_backend.hpp"

class QCheckBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTabWidget;
class PdfViewWidget;
class SignaturePad;
class QTemporaryDir;

// 「手写签名」窗口：手写或导入一张签名图，叠到 PDF 页面的指定位置上。
//
// 和「数字签名」不是一回事：数字签名用证书锁住整份文件的字节；
// 这里做的是**外观签名**——把笔迹图片贴到页面上（合同落款、审批签字）。
// 所以它不改原文、不加密，只往页面内容流末尾追加一段图片绘制。
//
// 位置有两种给法（同一套坐标，页面显示空间 pt、左上原点、y 向下）：
//   1) 点「在预览里框选位置」，在主页面的预览上拖一个框，松手自动填回来；
//   2) 直接填页码 + 四个坐标（没有预览时用）。
class SignImageDialog : public QDialog {
    Q_OBJECT

public:
    SignImageDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                    PdfViewWidget* viewer, QWidget* parent = nullptr);
    // 临时目录用 unique_ptr 持着（QTemporaryDir 不是 QObject），析构放在 cpp 里，
    // 免得 moc 生成的 TU 里遇到不完整类型。
    ~SignImageDialog() override;

signals:
    void logMessage(const QString& text);

private slots:
    void choosePenColor();
    void browseImage();
    void onImportModeChanged();
    void pickSelection();
    void fillFromSelection(int page, QRectF rect);
    void insertSignature();

private:
    // 当前要插入的图：手写板导出，或导入图片（可去白底）
    QImage currentSignature() const;
    void refreshImportPreview();
    void updatePadHint();
    void updateColorButton();

    std::shared_ptr<pw::IPdfBackend> backend_;
    QString source_;
    PdfViewWidget* viewer_ = nullptr;
    bool picking_ = false;

    QTabWidget* tabs_ = nullptr;
    SignaturePad* pad_ = nullptr;
    QPushButton* colorBtn_ = nullptr;
    QSpinBox* widthSpin_ = nullptr;
    QLabel* padHint_ = nullptr;

    QLineEdit* imagePath_ = nullptr;
    QLabel* imagePreview_ = nullptr;
    QCheckBox* transparentBg_ = nullptr;
    QSpinBox* thresholdSpin_ = nullptr;
    QImage imported_;

    QSpinBox* page_ = nullptr;
    QLabel* pageTotal_ = nullptr;
    QDoubleSpinBox* x0_ = nullptr;
    QDoubleSpinBox* y0_ = nullptr;
    QDoubleSpinBox* x1_ = nullptr;
    QDoubleSpinBox* y1_ = nullptr;
    QCheckBox* keepAspect_ = nullptr;
    QDoubleSpinBox* opacity_ = nullptr;
    QDoubleSpinBox* rotate_ = nullptr;
    QLabel* hint_ = nullptr;

    std::unique_ptr<QTemporaryDir> tempDir_;
};
