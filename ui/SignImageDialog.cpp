#include "SignImageDialog.h"
#include "I18nUi.h"
#include "SignaturePad.h"

#include <algorithm>
#include <cmath>

#include <QApplication>
#include <QCheckBox>
#include <QColorDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QImageReader>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPixmap>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QVBoxLayout>

#include "DialogCommon.h"
#include "PdfViewWidget.h"
#include "jianxpdf/path_util.hpp"

namespace {

QDoubleSpinBox* coordSpin(QWidget* parent, const char* name) {
    auto* spin = new QDoubleSpinBox(parent);
    spin->setObjectName(QString::fromUtf8(name));
    spin->setRange(0.0, 5000.0);
    spin->setDecimals(1);
    spin->setSingleStep(5.0);
    spin->setMaximumWidth(90);
    return spin;
}

// 把"白纸黑字"的签名照片/扫描件转成透明底：越接近白色越透明，
// 剩下的像素再按向下取整把发灰的纸底拉回笔迹本色。
// 已经有透明通道的 PNG 会保留原来的 alpha（两者相乘），不会被洗掉。
QImage removeWhiteBackground(const QImage& source, int threshold) {
    if (source.isNull()) return QImage();
    QImage image = source.convertToFormat(QImage::Format_ARGB32);
    const int th = std::clamp(threshold, 32, 255);
    const int floorValue = 255 - th;
    for (int y = 0; y < image.height(); ++y) {
        auto* line = reinterpret_cast<QRgb*>(image.scanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            const QRgb px = line[x];
            const int r = qRed(px);
            const int g = qGreen(px);
            const int b = qBlue(px);
            const int a0 = qAlpha(px);
            const int lum = (r * 299 + g * 587 + b * 114) / 1000;
            int alpha = (lum < th) ? (th - lum) * 255 / th : 0;
            alpha = alpha * a0 / 255;
            if (alpha <= 0) {
                line[x] = 0;
                continue;
            }
            auto normalize = [floorValue, th](int c) {
                return std::clamp((c - floorValue) * 255 / th, 0, 255);
            };
            line[x] = qRgba(normalize(r), normalize(g), normalize(b), alpha);
        }
    }
    return image;
}

}  // namespace

SignImageDialog::SignImageDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                                 PdfViewWidget* viewer, QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source), viewer_(viewer) {
    setWindowTitle(TR("手写签名 — %1").arg(QFileInfo(source_).fileName()));
    resize(680, 620);

    auto* root = new QVBoxLayout(this);

    auto* intro = new QLabel(
        TR("手写或导入一张签名图，贴到页面上的指定位置。只改另存出来的 PDF，源文件不动。"),
        this);
    intro->setWordWrap(true);
    root->addWidget(intro);

    // ---- 签名来源：手写 / 导入图片 ----
    tabs_ = new QTabWidget(this);
    tabs_->setObjectName(QStringLiteral("signImageTabs"));

    // 页签一：手写板
    auto* padPage = new QWidget(tabs_);
    auto* padLayout = new QVBoxLayout(padPage);
    padLayout->setContentsMargins(0, 8, 0, 0);
    pad_ = new SignaturePad(padPage);
    padLayout->addWidget(pad_, 1);

    auto* padTools = new QHBoxLayout();
    colorBtn_ = new QPushButton(TR("颜色…"), padPage);
    colorBtn_->setObjectName(QStringLiteral("signPenColor"));
    colorBtn_->setStyleSheet(QStringLiteral("text-align:left; padding-left:8px;"));
    padTools->addWidget(colorBtn_);
    padTools->addSpacing(8);
    padTools->addWidget(new QLabel(TR("笔粗细"), padPage));
    widthSpin_ = new QSpinBox(padPage);
    widthSpin_->setObjectName(QStringLiteral("signPenWidth"));
    widthSpin_->setRange(1, 16);
    widthSpin_->setValue(4);
    padTools->addWidget(widthSpin_);
    padTools->addStretch(1);
    auto* undoBtn = new QPushButton(TR("撤销一笔"), padPage);
    undoBtn->setObjectName(QStringLiteral("signUndo"));
    auto* clearBtn = new QPushButton(TR("清空"), padPage);
    clearBtn->setObjectName(QStringLiteral("signClear"));
    padTools->addWidget(undoBtn);
    padTools->addWidget(clearBtn);
    padLayout->addLayout(padTools);

    padHint_ = new QLabel(TR("用鼠标 / 触控笔写，导出时笔迹外的背景是透明的。"), padPage);
    padHint_->setStyleSheet(QStringLiteral("color:#666;"));
    padLayout->addWidget(padHint_);
    tabs_->addTab(padPage, TR("手写签名"));

    // 页签二：导入图片
    auto* importPage = new QWidget(tabs_);
    auto* importLayout = new QVBoxLayout(importPage);
    importLayout->setContentsMargins(0, 8, 0, 0);
    auto* pathRow = new QHBoxLayout();
    imagePath_ = new QLineEdit(importPage);
    imagePath_->setObjectName(QStringLiteral("signImagePath"));
    imagePath_->setPlaceholderText(TR("PNG / JPG / BMP，签名照片或扫描件都行"));
    auto* browseBtn = new QPushButton(TR("浏览…"), importPage);
    browseBtn->setObjectName(QStringLiteral("signImageBrowse"));
    pathRow->addWidget(imagePath_, 1);
    pathRow->addWidget(browseBtn);
    importLayout->addLayout(pathRow);

    imagePreview_ = new QLabel(TR("还没有选图片"), importPage);
    imagePreview_->setObjectName(QStringLiteral("signImagePreview"));
    imagePreview_->setAlignment(Qt::AlignCenter);
    imagePreview_->setMinimumHeight(150);
    imagePreview_->setStyleSheet(
        QStringLiteral("background:#FFFFFF; border:1px solid #C9CFD8; color:#9AA3AF;"));
    importLayout->addWidget(imagePreview_, 1);

    auto* bgRow = new QHBoxLayout();
    transparentBg_ = new QCheckBox(TR("把白底转成透明"), importPage);
    transparentBg_->setObjectName(QStringLiteral("signRemoveWhite"));
    transparentBg_->setChecked(true);
    thresholdSpin_ = new QSpinBox(importPage);
    thresholdSpin_->setObjectName(QStringLiteral("signWhiteThreshold"));
    thresholdSpin_->setRange(150, 252);
    thresholdSpin_->setValue(232);
    bgRow->addWidget(transparentBg_);
    bgRow->addWidget(thresholdSpin_);
    bgRow->addStretch(1);
    importLayout->addLayout(bgRow);
    tabs_->addTab(importPage, TR("导入图片"));
    root->addWidget(tabs_, 1);

    // ---- 落位 ----
    auto* placeBox = new QGroupBox(TR("插入位置"), this);
    placeBox->setObjectName(QStringLiteral("signPlaceBox"));
    auto* placeForm = new QFormLayout(placeBox);

    auto* pageRow = new QHBoxLayout();
    page_ = new QSpinBox(placeBox);
    page_->setObjectName(QStringLiteral("signPage"));
    page_->setRange(1, 1);
    pageRow->addWidget(new QLabel(TR("页码"), placeBox));
    pageRow->addWidget(page_);
    pageTotal_ = new QLabel(TR("共 %1 页").arg(1), placeBox);
    pageTotal_->setStyleSheet(QStringLiteral("color:#666;"));
    pageRow->addWidget(pageTotal_);
    pageRow->addStretch(1);
    placeForm->addRow(TR("位置"), pageRow);

    // 选区这一行自带「在预览里框选」：点了窗口收起，在页面上拖一个方框，
    // 松手后左上 / 右下四个坐标自动填回来（页码也一起带回来）。
    auto* rectRow = new QHBoxLayout();
    x0_ = coordSpin(placeBox, "signX0");
    y0_ = coordSpin(placeBox, "signY0");
    x1_ = coordSpin(placeBox, "signX1");
    y1_ = coordSpin(placeBox, "signY1");
    rectRow->addWidget(new QLabel(TR("左上 x"), placeBox));
    rectRow->addWidget(x0_);
    rectRow->addWidget(new QLabel(TR("y"), placeBox));
    rectRow->addWidget(y0_);
    rectRow->addSpacing(10);
    rectRow->addWidget(new QLabel(TR("右下 x"), placeBox));
    rectRow->addWidget(x1_);
    rectRow->addWidget(new QLabel(TR("y"), placeBox));
    rectRow->addWidget(y1_);
    rectRow->addSpacing(10);
    auto* pickBtn = new QPushButton(TR("在预览里框选…"), placeBox);
    pickBtn->setObjectName(QStringLiteral("signPickRect"));
    pickBtn->setToolTip(TR("点一下窗口会收起来：在页面上按住左键拖一个方框，松开后自动填回四个坐标"));
    rectRow->addWidget(pickBtn);
    rectRow->addStretch(1);
    placeForm->addRow(TR("选区(pt)"), rectRow);

    auto* optionRow = new QHBoxLayout();
    keepAspect_ = new QCheckBox(TR("保持比例"), placeBox);
    keepAspect_->setObjectName(QStringLiteral("signKeepAspect"));
    keepAspect_->setChecked(true);
    keepAspect_->setToolTip(TR("勾选：等比缩放到框内并居中；不勾：拉伸铺满整个框"));
    optionRow->addWidget(keepAspect_);
    optionRow->addSpacing(12);
    optionRow->addWidget(new QLabel(TR("不透明度"), placeBox));
    opacity_ = new QDoubleSpinBox(placeBox);
    opacity_->setObjectName(QStringLiteral("signOpacity"));
    opacity_->setRange(0.05, 1.0);
    opacity_->setSingleStep(0.05);
    opacity_->setDecimals(2);
    opacity_->setValue(1.0);
    optionRow->addWidget(opacity_);
    optionRow->addSpacing(12);
    optionRow->addWidget(new QLabel(TR("旋转"), placeBox));
    rotate_ = new QDoubleSpinBox(placeBox);
    rotate_->setObjectName(QStringLiteral("signRotate"));
    rotate_->setRange(-180.0, 180.0);
    rotate_->setSingleStep(1.0);
    rotate_->setDecimals(1);
    rotate_->setSuffix(QStringLiteral("°"));
    optionRow->addWidget(rotate_);
    optionRow->addStretch(1);
    placeForm->addRow(TR("样式"), optionRow);

    root->addWidget(placeBox);

    hint_ = new QLabel(TR("提示：点选区右边的「在预览里框选…」，窗口会收起，在页面上拖一个方框即可回填坐标。"),
                       this);
    hint_->setWordWrap(true);
    hint_->setStyleSheet(QStringLiteral("color:#666;"));
    root->addWidget(hint_);

    auto* btnRow = new QHBoxLayout();
    btnRow->addStretch(1);
    auto* applyBtn = new QPushButton(TR("插入签名并另存为…"), this);
    applyBtn->setObjectName(QStringLiteral("signApply"));
    applyBtn->setDefault(true);
    btnRow->addWidget(applyBtn);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    // ---- 信号 ----
    connect(colorBtn_, &QPushButton::clicked, this, &SignImageDialog::choosePenColor);
    connect(widthSpin_, &QSpinBox::valueChanged, this, [this](int value) { pad_->setPenWidth(value); });
    connect(undoBtn, &QPushButton::clicked, this, [this] { pad_->undoStroke(); });
    connect(clearBtn, &QPushButton::clicked, this, [this] { pad_->clearStrokes(); });
    connect(pad_, &SignaturePad::strokesChanged, this, &SignImageDialog::updatePadHint);

    connect(browseBtn, &QPushButton::clicked, this, &SignImageDialog::browseImage);
    connect(imagePath_, &QLineEdit::editingFinished, this, &SignImageDialog::refreshImportPreview);
    connect(transparentBg_, &QCheckBox::toggled, this, &SignImageDialog::refreshImportPreview);
    connect(thresholdSpin_, &QSpinBox::valueChanged, this, &SignImageDialog::refreshImportPreview);
    connect(tabs_, &QTabWidget::currentChanged, this, &SignImageDialog::onImportModeChanged);

    connect(pickBtn, &QPushButton::clicked, this, &SignImageDialog::pickSelection);
    connect(applyBtn, &QPushButton::clicked, this, &SignImageDialog::insertSignature);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);

    if (viewer_ != nullptr) {
        connect(viewer_, &PdfViewWidget::rectSelected, this, &SignImageDialog::fillFromSelection);
    }

    // ---- 初始状态：页数、默认选区 ----
    int pageCount = 0;
    double pageW = 595.0;
    double pageH = 842.0;
    if (backend_ != nullptr && backend_->available()) {
        auto opened = backend_->open(pw::fsPath(source_.toUtf8().toStdString()));
        if (opened.ok()) {
            pageCount = opened.value()->info().pageCount;
            pw::PageInfo info;
            if (opened.value()->pageInfo(0, &info).ok()) {
                pageW = info.widthPt;
                pageH = info.heightPt;
            }
        }
    }
    if (pageCount <= 0) pageCount = 1;
    page_->setRange(1, pageCount);
    pageTotal_->setText(TR("共 %1 页").arg(pageCount));
    if (viewer_ != nullptr && viewer_->currentPath() == source_ && viewer_->currentPage() >= 1) {
        page_->setValue(std::min(viewer_->currentPage(), pageCount));
    }

    // 默认落在页面右下方的落款区，用户直接拖框或改坐标都行
    const double defaultW = std::min(190.0, pageW * 0.4);
    const double defaultH = std::min(70.0, pageH * 0.12);
    x0_->setValue(std::max(0.0, pageW - defaultW - 60.0));
    y0_->setValue(std::max(0.0, pageH - defaultH - 90.0));
    x1_->setValue(x0_->value() + defaultW);
    y1_->setValue(y0_->value() + defaultH);

    pad_->setPenWidth(widthSpin_->value());
    updatePadHint();
    updateColorButton();
    refreshImportPreview();
}

SignImageDialog::~SignImageDialog() = default;

void SignImageDialog::updateColorButton() {
    const QColor color = pad_->penColor();
    colorBtn_->setText(TR("颜色"));
    colorBtn_->setStyleSheet(
        QStringLiteral("text-align:left; padding-left:8px; border-left:14px solid %1;")
            .arg(color.name()));
}

void SignImageDialog::choosePenColor() {
    const QColor color = QColorDialog::getColor(pad_->penColor(), this, TR("笔迹颜色"));
    if (!color.isValid()) return;
    pad_->setPenColor(color);
    updateColorButton();
}

void SignImageDialog::updatePadHint() {
    if (padHint_ == nullptr) return;
    if (pad_->isEmpty()) {
        padHint_->setText(TR("用鼠标 / 触控笔写，导出时笔迹外的背景是透明的。"));
    } else {
        padHint_->setText(TR("已经写了 %1 笔；导出时笔迹外的背景是透明的。").arg(pad_->strokeCount()));
    }
}

void SignImageDialog::onImportModeChanged() {
    const bool importMode = tabs_->currentIndex() == 1;
    if (importMode && hint_ != nullptr) {
        hint_->setText(TR("导入的照片默认按 232 阈值去白底；笔迹浅就往右调，笔迹边缘被吃掉就往左调。"));
    } else if (hint_ != nullptr) {
        hint_->setText(
            TR("提示：点选区右边的「在预览里框选…」，窗口会收起，在页面上拖一个方框即可回填坐标。"));
    }
}

void SignImageDialog::browseImage() {
    const QString file = QFileDialog::getOpenFileName(
        this, TR("选择签名图片"), QFileInfo(source_).absolutePath(),
        TR("图片 (*.png *.jpg *.jpeg *.bmp *.tif *.tiff);;所有文件 (*)"));
    if (file.isEmpty()) return;
    imagePath_->setText(file);
    refreshImportPreview();
}

void SignImageDialog::refreshImportPreview() {
    if (imagePreview_ == nullptr) return;
    const QString path = imagePath_->text().trimmed();
    if (path.isEmpty() || !QFileInfo::exists(path)) {
        imported_ = QImage();
        imagePreview_->setPixmap(QPixmap());
        imagePreview_->setText(TR("还没有选图片"));
        return;
    }

    QImageReader reader(path);
    reader.setAutoTransform(true);  // 手机拍的照片按 EXIF 方向转正
    const QImage raw = reader.read();
    if (raw.isNull()) {
        imported_ = QImage();
        imagePreview_->setPixmap(QPixmap());
        imagePreview_->setText(TR("这张图读不出来：%1").arg(reader.errorString()));
        return;
    }

    imported_ = transparentBg_->isChecked()
                    ? removeWhiteBackground(raw, thresholdSpin_->value())
                    : raw.convertToFormat(QImage::Format_ARGB32);
    imagePreview_->setText(QString());
    imagePreview_->setPixmap(QPixmap::fromImage(imported_)
                                 .scaled(QSize(520, 170), Qt::KeepAspectRatio,
                                         Qt::SmoothTransformation));
}

void SignImageDialog::pickSelection() {
    enterPickMode(this, viewer_, &picking_, source_);
}

void SignImageDialog::fillFromSelection(int page, QRectF rect) {
    if (!picking_) return;
    page_->setValue(page);
    x0_->setValue(rect.left());
    y0_->setValue(rect.top());
    x1_->setValue(rect.right());
    y1_->setValue(rect.bottom());
    if (hint_ != nullptr) {
        hint_->setText(TR("已取到第 %1 页的选区：%2,%3 → %4,%5")
                           .arg(page)
                           .arg(rect.left(), 0, 'f', 1)
                           .arg(rect.top(), 0, 'f', 1)
                           .arg(rect.right(), 0, 'f', 1)
                           .arg(rect.bottom(), 0, 'f', 1));
    }
    finishPickMode(this, viewer_, &picking_);
}

QImage SignImageDialog::currentSignature() const {
    if (tabs_->currentIndex() == 0) return pad_->toImage();
    return imported_;
}

void SignImageDialog::insertSignature() {
    const QImage image = currentSignature();
    if (image.isNull()) {
        QMessageBox::information(this, TR("还没有签名"),
                                 tabs_->currentIndex() == 0
                                     ? TR("先在白板上手写一个签名。")
                                     : TR("先选一张能读出来的签名图片。"));
        return;
    }

    pw::ImageStampSpec spec;
    spec.page = page_->value() - 1;
    spec.rect.x0 = x0_->value();
    spec.rect.y0 = y0_->value();
    spec.rect.x1 = x1_->value();
    spec.rect.y1 = y1_->value();
    spec.keepAspect = keepAspect_->isChecked();
    spec.opacity = opacity_->value();
    spec.rotateDeg = rotate_->value();
    if (spec.rect.empty()) {
        QMessageBox::information(this, TR("选区太小"),
                                 TR("先框一个像样的区域（宽高至少几个 pt），再插入。"));
        return;
    }

    const QString out = QFileDialog::getSaveFileName(this, TR("签名结果"),
                                                     suggestPdfOutput(source_, TR("_签名")),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    if (!tempDir_ || !tempDir_->isValid()) tempDir_ = std::make_unique<QTemporaryDir>();
    if (!tempDir_->isValid()) {
        QMessageBox::warning(this, TR("无法写入临时文件"),
                             TR("系统临时目录不可用，没法生成签名图片。"));
        return;
    }
    const QString tempImage = tempDir_->filePath(QStringLiteral("signature.png"));
    if (!image.save(tempImage, "PNG")) {
        QMessageBox::warning(this, TR("签名图片保存失败"), tempImage);
        return;
    }
    spec.imagePath = pw::fsPath(tempImage.toUtf8().toStdString());

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const pw::Status st = backend_->stampImage(
        pw::fsPath(source_.toUtf8().toStdString()), pw::fsPath(out.toUtf8().toStdString()), spec);
    QApplication::restoreOverrideCursor();

    if (!st.ok()) {
        QMessageBox::warning(this, TR("插入签名失败"), QString::fromStdString(st.toString()));
        return;
    }
    emit logMessage(TR("已在第 %1 页插入手写签名 -> %2").arg(page_->value()).arg(out));
    QMessageBox::information(this, TR("已插入签名"),
                             TR("已写入：%1\n\n源文件没有改动。").arg(out));
}
