#include "PrintDialog.h"
#include "I18nUi.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPageLayout>
#include <QPageSize>
#include <QPainter>
#include <QPrintPreviewWidget>
#include <QPrinter>
#include <QPrinterInfo>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

#include "pdfword/page_selection.hpp"

namespace {

QString stateName(QPrinter::PrinterState state) {
    switch (state) {
        case QPrinter::Idle: return TR("就绪");
        case QPrinter::Active: return TR("打印中");
        case QPrinter::Aborted: return TR("已中止");
        case QPrinter::Error: return TR("错误");
        default: break;
    }
    return TR("未知");
}

QString duplexName(QPrinter::DuplexMode mode) {
    switch (mode) {
        case QPrinter::DuplexNone: return TR("单面");
        case QPrinter::DuplexAuto: return TR("自动");
        case QPrinter::DuplexLongSide: return TR("双面（长边翻转）");
        case QPrinter::DuplexShortSide: return TR("双面（短边翻转）");
        default: break;
    }
    return TR("单面");
}

QString colorName(QPrinter::ColorMode mode) {
    return mode == QPrinter::GrayScale ? TR("灰度") : TR("彩色");
}

// 「A4（210 × 297 mm）」：把驱动给的 name 和实际毫米尺寸一起写出来，
// 不同驱动对同一个尺寸的叫法不一样，用户看数字最不会选错。
QString pageSizeText(const QPageSize& size) {
    const QSizeF mm = size.size(QPageSize::Millimeter);
    if (!mm.isValid() || mm.isEmpty()) return size.name();
    return QStringLiteral("%1（%2 × %3 mm）")
        .arg(size.name(), QString::number(mm.width(), 'f', 0), QString::number(mm.height(), 'f', 0));
}

}  // namespace

PrintDialog::PrintDialog(std::shared_ptr<pw::IPdfDocument> doc, const QString& sourcePath,
                         int currentPage, int onlyPage, QWidget* parent)
    : QDialog(parent), doc_(std::move(doc)), source_(sourcePath), currentPage_(qMax(1, currentPage)) {
    setWindowTitle(TR("打印 — %1").arg(QFileInfo(source_).fileName()));
    resize(1000, 700);

    printer_ = new QPrinter(QPrinter::HighResolution);
    printer_->setDocName(QFileInfo(source_).completeBaseName());
    printer_->setCreator(QStringLiteral("Pdf-Toolkit"));

    buildUi();
    fillPrinters();
    fillCapabilities();

    // 「只打这一页」进来的：直接选指定页码，省得用户再点一遍
    if (onlyPage > 0) {
        rangeRadio_->setChecked(true);
        rangeEdit_->setText(QString::number(onlyPage));
    }
    rangeEdit_->setEnabled(rangeRadio_->isChecked());
    percentSpin_->setEnabled(scalingCombo_->currentData().toInt() == 2);

    connect(printerCombo_, &QComboBox::currentIndexChanged, this, [this] {
        fillCapabilities();
        applySettingsToPrinter();
        updateSummary();
        refreshPreview();
    });
    connect(paperCombo_, &QComboBox::currentIndexChanged, this, [this] {
        applySettingsToPrinter();
        updateSummary();
        refreshPreview();
    });
    connect(orientCombo_, &QComboBox::currentIndexChanged, this, [this] {
        applySettingsToPrinter();
        refreshPreview();
    });
    connect(duplexCombo_, &QComboBox::currentIndexChanged, this, [this] {
        applySettingsToPrinter();
        refreshPreview();
    });
    connect(colorCombo_, &QComboBox::currentIndexChanged, this, [this] {
        applySettingsToPrinter();
        refreshPreview();
    });
    connect(copiesSpin_, &QSpinBox::valueChanged, this, [this] {
        applySettingsToPrinter();
        updateSummary();
    });
    connect(autoRotateBox_, &QCheckBox::toggled, this, [this] { refreshPreview(); });
    connect(scalingCombo_, &QComboBox::currentIndexChanged, this, [this] {
        percentSpin_->setEnabled(scalingCombo_->currentData().toInt() == 2);
        updateSummary();
        refreshPreview();
    });
    connect(percentSpin_, &QSpinBox::valueChanged, this, [this] { refreshPreview(); });

    connect(allPagesRadio_, &QRadioButton::toggled, this, [this](bool on) {        rangeEdit_->setEnabled(rangeRadio_->isChecked());
        updateSummary();
        if (on) refreshPreview();
    });
    connect(currentPageRadio_, &QRadioButton::toggled, this, [this](bool on) {
        rangeEdit_->setEnabled(rangeRadio_->isChecked());
        updateSummary();
        if (on) refreshPreview();
    });
    connect(rangeRadio_, &QRadioButton::toggled, this, [this](bool on) {
        rangeEdit_->setEnabled(on);
        updateSummary();
        refreshPreview();
    });
    connect(rangeEdit_, &QLineEdit::editingFinished, this, [this] {
        updateSummary();
        refreshPreview();
    });

    connect(printBtn_, &QPushButton::clicked, this, &PrintDialog::printNow);
    connect(preview_, &QPrintPreviewWidget::paintRequested, this, [this](QPrinter* printer) {
        std::vector<int> pages;
        collectPages(&pages);  // 页码写错时就是空表：预览显示空白页面
        QPainter painter(printer);
        drawPages(&painter, printer, pages);
    });

    applySettingsToPrinter();
    updateSummary();
    // 第一次预览等窗口布局好再生成，否则 QPrintPreviewWidget 的尺寸还是 0
    QTimer::singleShot(0, this, [this] { refreshPreview(); });
}

PrintDialog::~PrintDialog() {
    // 预览控件持有 printer_ 的裸指针：必须先把它删掉，再删打印机
    delete preview_;
    preview_ = nullptr;
    delete printer_;
    printer_ = nullptr;
}

void PrintDialog::buildUi() {
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(10, 10, 10, 10);
    outer->setSpacing(8);

    auto* body = new QHBoxLayout();
    body->setSpacing(10);

    auto* left = new QWidget(this);
    left->setMinimumWidth(320);
    auto* leftLayout = new QVBoxLayout(left);
    // 留一点边距：左栏在滚动区里，贴着边会把分组框的边框切掉半条
    leftLayout->setContentsMargins(6, 6, 6, 6);
    leftLayout->setSpacing(8);

    // ---- 打印机 + 能力 ----
    auto* printerBox = new QGroupBox(TR("打印机"), left);
    auto* printerLayout = new QVBoxLayout(printerBox);
    printerCombo_ = new QComboBox(printerBox);
    printerCombo_->setObjectName(QStringLiteral("printPrinter"));
    printerLayout->addWidget(printerCombo_);

    stateLabel_ = new QLabel(printerBox);
    stateLabel_->setStyleSheet(QStringLiteral("color:#666;"));
    printerLayout->addWidget(stateLabel_);

    capacityLabel_ = new QLabel(printerBox);
    capacityLabel_->setWordWrap(true);
    capacityLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    capacityLabel_->setStyleSheet(QStringLiteral("color:#555; font-size:11px;"));
    printerLayout->addWidget(capacityLabel_);
    leftLayout->addWidget(printerBox);

    // ---- 纸张与方向 ----
    auto* paperBox = new QGroupBox(TR("纸张与方向"), left);
    auto* paperForm = new QFormLayout(paperBox);
    paperForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    paperCombo_ = new QComboBox(paperBox);
    paperCombo_->setObjectName(QStringLiteral("printPaper"));
    paperForm->addRow(TR("纸张"), paperCombo_);

    orientCombo_ = new QComboBox(paperBox);
    orientCombo_->setObjectName(QStringLiteral("printOrientation"));
    orientCombo_->addItem(TR("纵向"), 0);
    orientCombo_->addItem(TR("横向"), 1);
    paperForm->addRow(TR("方向"), orientCombo_);

    autoRotateBox_ = new QCheckBox(TR("自动旋转页面以适配纸张"), paperBox);
    autoRotateBox_->setChecked(true);
    autoRotateBox_->setToolTip(TR("横向页面打到纵向纸上时旋转 90°，尽量占满可打印区域"));
    paperForm->addRow(QString(), autoRotateBox_);
    leftLayout->addWidget(paperBox);

    // ---- 份数 / 双面 / 颜色 ----
    auto* outputBox = new QGroupBox(TR("份数与输出"), left);
    auto* outputForm = new QFormLayout(outputBox);
    outputForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    copiesSpin_ = new QSpinBox(outputBox);
    copiesSpin_->setRange(1, 999);
    copiesSpin_->setValue(1);
    outputForm->addRow(TR("份数"), copiesSpin_);

    duplexCombo_ = new QComboBox(outputBox);
    duplexCombo_->setObjectName(QStringLiteral("printDuplex"));
    outputForm->addRow(TR("双面"), duplexCombo_);

    colorCombo_ = new QComboBox(outputBox);
    colorCombo_->setObjectName(QStringLiteral("printColor"));
    outputForm->addRow(TR("颜色"), colorCombo_);
    leftLayout->addWidget(outputBox);

    // ---- 页码范围 ----
    auto* rangeBox = new QGroupBox(TR("页码范围"), left);
    auto* rangeLayout = new QVBoxLayout(rangeBox);

    allPagesRadio_ = new QRadioButton(TR("全部页"), rangeBox);
    allPagesRadio_->setObjectName(QStringLiteral("printAllPages"));
    allPagesRadio_->setChecked(true);
    rangeLayout->addWidget(allPagesRadio_);

    currentPageRadio_ = new QRadioButton(TR("当前页（第 %1 页）").arg(currentPage_), rangeBox);
    currentPageRadio_->setObjectName(QStringLiteral("printCurrentPage"));
    rangeLayout->addWidget(currentPageRadio_);

    auto* rangeRow = new QHBoxLayout();
    rangeRadio_ = new QRadioButton(TR("指定页码"), rangeBox);
    rangeRadio_->setObjectName(QStringLiteral("printRangePages"));
    rangeRow->addWidget(rangeRadio_);
    rangeEdit_ = new QLineEdit(rangeBox);
    rangeEdit_->setObjectName(QStringLiteral("printRangeEdit"));
    rangeEdit_->setPlaceholderText(TR("例如 1-3,5"));
    rangeRow->addWidget(rangeEdit_, 1);
    rangeLayout->addLayout(rangeRow);
    leftLayout->addWidget(rangeBox);

    // ---- 缩放 ----
    auto* scaleBox = new QGroupBox(TR("缩放"), left);
    auto* scaleRow = new QHBoxLayout(scaleBox);
    scalingCombo_ = new QComboBox(scaleBox);
    scalingCombo_->setObjectName(QStringLiteral("printScaling"));
    scalingCombo_->addItem(TR("适合可打印区域"), 0);
    scalingCombo_->addItem(TR("实际大小（100%）"), 1);
    scalingCombo_->addItem(TR("自定义百分比"), 2);
    scalingCombo_->setToolTip(TR("「实际大小」不缩放：页面比纸张大时超出部分会被裁掉"));
    scaleRow->addWidget(scalingCombo_, 1);

    percentSpin_ = new QSpinBox(scaleBox);
    percentSpin_->setRange(10, 400);
    percentSpin_->setValue(100);
    percentSpin_->setSuffix(QStringLiteral(" %"));
    percentSpin_->setEnabled(false);
    scaleRow->addWidget(percentSpin_);
    leftLayout->addWidget(scaleBox);

    leftLayout->addStretch(1);

    // 左栏内容比预览高时自己滚：小屏或系统字号调大也不会把「缩放」那一栏裁掉
    auto* leftScroll = new QScrollArea(this);
    leftScroll->setObjectName(QStringLiteral("printOptionsScroll"));
    leftScroll->setWidgetResizable(true);
    leftScroll->setFrameShape(QFrame::NoFrame);
    leftScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    leftScroll->setWidget(left);
    leftScroll->setMinimumWidth(430);
    leftScroll->setMaximumWidth(560);
    body->addWidget(leftScroll, 0);

    preview_ = new QPrintPreviewWidget(printer_, this);
    preview_->setObjectName(QStringLiteral("printPreview"));
    preview_->setMinimumSize(420, 520);
    preview_->setZoomMode(QPrintPreviewWidget::FitInView);
    body->addWidget(preview_, 1);
    outer->addLayout(body, 1);

    // ---- 底部：摘要 + 打印/关闭 ----
    auto* bottom = new QHBoxLayout();
    summaryLabel_ = new QLabel(this);
    summaryLabel_->setWordWrap(true);
    summaryLabel_->setStyleSheet(QStringLiteral("color:#666;"));
    bottom->addWidget(summaryLabel_, 1);

    printBtn_ = new QPushButton(TR("打印"), this);
    printBtn_->setObjectName(QStringLiteral("printSubmit"));
    printBtn_->setDefault(true);
    printBtn_->setMinimumWidth(96);
    bottom->addWidget(printBtn_);

    auto* closeBtn = new QPushButton(TR("关闭"), this);
    closeBtn->setMinimumWidth(96);
    closeBtn->setAutoDefault(false);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::reject);
    bottom->addWidget(closeBtn);
    outer->addLayout(bottom);
}

void PrintDialog::fillPrinters() {
    const QString defaultName = QPrinterInfo::defaultPrinterName();
    const QList<QPrinterInfo> printers = QPrinterInfo::availablePrinters();

    QSignalBlocker blocker(printerCombo_);
    printerCombo_->clear();
    for (const QPrinterInfo& info : printers) {
        QString text = info.printerName();
        if (info.isDefault()) text += TR("（默认）");
        if (info.isRemote()) text += TR("（网络）");
        printerCombo_->addItem(text, info.printerName());
    }

    if (printers.isEmpty()) {
        printerCombo_->addItem(TR("没有找到打印机"), QString());
        printerCombo_->setEnabled(false);
        return;
    }
    const int index = printerCombo_->findData(defaultName);
    printerCombo_->setCurrentIndex(index >= 0 ? index : 0);
}

void PrintDialog::fillCapabilities() {
    const QString name = printerCombo_->currentData().toString();
    QPrinterInfo info = name.isEmpty() ? QPrinterInfo() : QPrinterInfo::printerInfo(name);

    {
        QSignalBlocker b1(paperCombo_);
        QSignalBlocker b2(orientCombo_);
        QSignalBlocker b3(duplexCombo_);
        QSignalBlocker b4(colorCombo_);

        if (info.isNull()) {
            stateLabel_->setText(TR("打印机：未选择"));
            capacityLabel_->setText(TR("系统里没有找到打印机。请先在 Windows 的「设置 → 蓝牙和设备 → "
                                       "打印机和扫描仪」里添加一台，再来打印。"));
            paperCombo_->clear();
            duplexCombo_->clear();
            colorCombo_->clear();
            paperCombo_->setEnabled(false);
            orientCombo_->setEnabled(false);
            duplexCombo_->setEnabled(false);
            colorCombo_->setEnabled(false);
            return;
        }

        // ---- 纸张：驱动支持哪些就列哪些 ----
        const QList<QPageSize> sizes = info.supportedPageSizes();
        const QPageSize defaultPage = info.defaultPageSize();
        paperCombo_->clear();
        for (const QPageSize& size : sizes) {
            paperCombo_->addItem(pageSizeText(size), QVariant::fromValue(size));
        }
        int paperIndex = 0;
        if (defaultPage.isValid() && defaultPage.id() != QPageSize::Custom) {
            for (int i = 0; i < paperCombo_->count(); ++i) {
                if (paperCombo_->itemData(i).value<QPageSize>().id() == defaultPage.id()) {
                    paperIndex = i;
                    break;
                }
            }
        }
        paperCombo_->setCurrentIndex(paperIndex);
        paperCombo_->setEnabled(paperCombo_->count() > 0);

        // ---- 方向：默认按第一页的长宽选；用户换过就保留他的选择 ----
        const bool hadOrientation = orientCombo_->count() > 0;
        const int oldOrientation = hadOrientation ? orientCombo_->currentData().toInt() : -1;
        int orientation = oldOrientation;
        if (orientation < 0) {
            orientation = 0;
            if (doc_ != nullptr && doc_->info().pageCount > 0) {
                pw::PageInfo pi;
                if (doc_->pageInfo(0, &pi).ok() && pi.widthPt > pi.heightPt) orientation = 1;
            }
        }
        if (!hadOrientation) {
            orientCombo_->addItem(TR("纵向"), 0);
            orientCombo_->addItem(TR("横向"), 1);
        }
        orientCombo_->setCurrentIndex(orientation == 1 ? 1 : 0);
        orientCombo_->setEnabled(true);

        // ---- 双面：只列驱动支持的模式 ----
        QList<QPrinter::DuplexMode> duplexModes = info.supportedDuplexModes();
        duplexCombo_->clear();
        for (QPrinter::DuplexMode mode : duplexModes) {
            duplexCombo_->addItem(duplexName(mode), static_cast<int>(mode));
        }
        if (duplexCombo_->count() == 0) {
            duplexCombo_->addItem(TR("单面"), static_cast<int>(QPrinter::DuplexNone));
        }
        duplexCombo_->setEnabled(duplexCombo_->count() > 1);
        const int wantedDuplex = duplexCombo_->findData(static_cast<int>(info.defaultDuplexMode()));
        if (wantedDuplex >= 0) duplexCombo_->setCurrentIndex(wantedDuplex);

        // ---- 颜色 ----
        QList<QPrinter::ColorMode> colorModes = info.supportedColorModes();
        colorCombo_->clear();
        for (QPrinter::ColorMode mode : colorModes) {
            colorCombo_->addItem(colorName(mode), static_cast<int>(mode));
        }
        if (colorCombo_->count() == 0) {
            colorCombo_->addItem(colorName(QPrinter::Color), static_cast<int>(QPrinter::Color));
        }
        const int wantedColor = colorCombo_->findData(static_cast<int>(info.defaultColorMode()));
        if (wantedColor >= 0) colorCombo_->setCurrentIndex(wantedColor);
        colorCombo_->setEnabled(colorCombo_->count() > 1);

        // ---- 能力摘要：把驱动报上来的东西都摊开，省得用户猜 ----
        QStringList lines;
        lines << TR("状态：%1").arg(stateName(info.state()));
        if (!info.location().isEmpty()) lines << TR("位置：%1").arg(info.location());
        if (!info.makeAndModel().isEmpty()) lines << TR("型号：%1").arg(info.makeAndModel());
        lines << (sizes.isEmpty()
                      ? TR("纸张：由驱动决定")
                      : TR("纸张：%1 种%2")
                            .arg(sizes.size())
                            .arg(info.supportsCustomPageSizes() ? TR("，支持自定义尺寸") : QString()));

        QStringList resolutions;
        for (int dpi : info.supportedResolutions()) resolutions << QString::number(dpi);
        lines << (resolutions.isEmpty() ? TR("分辨率：由驱动决定")
                                        : TR("分辨率：%1 dpi").arg(resolutions.join(QStringLiteral(" / "))));

        QStringList duplexNames;
        for (QPrinter::DuplexMode mode : info.supportedDuplexModes()) duplexNames << duplexName(mode);
        lines << (duplexNames.isEmpty() ? TR("双面：不支持")
                                        : TR("双面：%1").arg(duplexNames.join(QStringLiteral("、"))));

        QStringList colorNames;
        for (QPrinter::ColorMode mode : info.supportedColorModes()) colorNames << colorName(mode);
        lines << (colorNames.isEmpty() ? TR("颜色：彩色") : TR("颜色：%1").arg(colorNames.join(QStringLiteral("、"))));

        const QPageSize maxSize = info.maximumPhysicalPageSize();
        if (maxSize.isValid() && !maxSize.name().isEmpty()) {
            lines << TR("最大纸张：%1").arg(pageSizeText(maxSize));
        }
        capacityLabel_->setText(lines.join(QStringLiteral("\n")));
        stateLabel_->setText(TR("已选择：%1").arg(name));
    }
}

void PrintDialog::applySettingsToPrinter() {
    if (printer_ == nullptr) return;

    printer_->setPrinterName(printerCombo_->currentData().toString());
    printer_->setDocName(QFileInfo(source_).completeBaseName());
    printer_->setResolution(QPrinter::HighResolution);

    const QPageSize size = paperCombo_->currentData().value<QPageSize>();
    if (size.isValid()) printer_->setPageSize(size);
    printer_->setPageOrientation(orientCombo_->currentData().toInt() == 1 ? QPageLayout::Landscape
                                                                           : QPageLayout::Portrait);

    if (duplexCombo_->count() > 0) {
        printer_->setDuplex(static_cast<QPrinter::DuplexMode>(duplexCombo_->currentData().toInt()));
    }
    if (colorCombo_->count() > 0) {
        printer_->setColorMode(static_cast<QPrinter::ColorMode>(colorCombo_->currentData().toInt()));
    }
    printer_->setCopyCount(copiesSpin_->value());
    printer_->setFullPage(false);
}

bool PrintDialog::collectPages(std::vector<int>* out) {
    rangeError_.clear();
    if (out == nullptr) return false;
    out->clear();
    if (doc_ == nullptr) {
        rangeError_ = TR("没有打开任何 PDF");
        return false;
    }

    const int count = doc_->info().pageCount;
    if (count <= 0) {
        rangeError_ = TR("这个 PDF 没有可打印的页面");
        return false;
    }

    if (allPagesRadio_->isChecked()) {
        out->reserve(static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) out->push_back(i);
        return true;
    }
    if (currentPageRadio_->isChecked()) {
        out->push_back(qBound(1, currentPage_, count) - 1);
        return true;
    }

    const QString spec = rangeEdit_->text().trimmed();
    if (spec.isEmpty()) {
        rangeError_ = TR("请填写页码，例如 1-3,5");
        return false;
    }
    const pw::Result<std::vector<int>> parsed =
        pw::parsePageSpec(spec.toUtf8().toStdString(), count);
    if (!parsed.ok()) {
        rangeError_ = QString::fromStdString(parsed.status().message());
        return false;
    }
    *out = parsed.value();
    if (out->empty()) {
        rangeError_ = TR("这个页码范围里没有页");
        return false;
    }
    return true;
}

void PrintDialog::updateSummary() {
    std::vector<int> pages;
    const bool ok = collectPages(&pages);

    QString rangeText;
    if (!ok) {
        rangeText = rangeError_;
    } else if (allPagesRadio_->isChecked()) {
        rangeText = TR("全部 %1 页").arg(pages.size());
    } else {
        rangeText = TR("%1 页：%2")
                        .arg(QString::number(pages.size()),
                             QString::fromStdString(pw::formatPageSpec(pages)));
    }

    const QString scaleText = scalingCombo_->currentData().toInt() == 2
                                  ? QStringLiteral("%1 %").arg(percentSpin_->value())
                                  : scalingCombo_->currentText();

    QStringList parts;
    parts << paperCombo_->currentText();
    parts << orientCombo_->currentText();
    parts << TR("%1 份").arg(copiesSpin_->value());
    parts << TR("缩放：%1").arg(scaleText);
    parts << rangeText;
    summaryLabel_->setText(parts.join(QStringLiteral(" · ")));
    summaryLabel_->setStyleSheet(ok ? QStringLiteral("color:#666;") : QStringLiteral("color:#b00020;"));

    printBtn_->setEnabled(ok && !pages.empty() && !printerCombo_->currentData().toString().isEmpty());
}

void PrintDialog::refreshPreview() {
    updateSummary();
    if (preview_ == nullptr) return;
    if (!printing_) {
        // 预览只需要到屏幕够清晰的精度：150dpi 的整页约 1200px，落到窗口里还有富余；
        // 跟真打印用同一套 pt 坐标和绘制逻辑，所以构图完全一致，只是位图精度低一点。
        printer_->setResolution(150);
    }
    preview_->updatePreview();
}

void PrintDialog::printNow() {
    std::vector<int> pages;
    if (!collectPages(&pages) || pages.empty()) {
        updateSummary();
        QMessageBox::warning(this, TR("打印"), rangeError_);
        return;
    }
    applySettingsToPrinter();
    if (printer_->printerName().isEmpty()) {
        QMessageBox::warning(this, TR("打印"), TR("没有可用的打印机，先安装打印机再打印。"));
        return;
    }

    // 真要出纸了：回到驱动高 dpi（applySettings 已经设了，这里再确认一次，别被预览的 150dpi 残留）
    printing_ = true;
    printer_->setResolution(QPrinter::HighResolution);

    QApplication::setOverrideCursor(Qt::WaitCursor);
    QPainter painter;
    if (!painter.begin(printer_)) {
        printing_ = false;
        QApplication::restoreOverrideCursor();
        QMessageBox::warning(this, TR("打印失败"), TR("无法开始打印作业，请检查打印机是否在线。"));
        return;
    }
    drawPages(&painter, printer_, pages);
    painter.end();
    printing_ = false;
    QApplication::restoreOverrideCursor();

    emit logMessage(TR("已提交打印：%1 页 → %2").arg(pages.size()).arg(printer_->printerName()));
    accept();
}

void PrintDialog::drawPages(QPainter* painter, QPrinter* printer, const std::vector<int>& pages) {
    if (painter == nullptr || printer == nullptr || doc_ == nullptr) return;
    if (pages.empty()) return;

    const int dpi = qMax(1, printer->resolution());
    // 预览时 QPainter 画在 QPicture 上，真打印时画在 QPrinter 自己身上。
    // 用这个区分来压预览的渲染尺寸，真打印始终按 DPI 出图。
    const bool previewing = painter->device() != printer;

    const QRectF printable = printer->pageLayout().paintRectPixels(dpi);
    if (!printable.isValid() || printable.isEmpty()) return;

    const double ptToPx = static_cast<double>(dpi) / 72.0;
    const int scaleMode = scalingCombo_->currentData().toInt();
    const double percent = percentSpin_->value() / 100.0;
    const bool autoRotate = autoRotateBox_->isChecked();
    const double kPreviewMaxSide = 2000.0;

    painter->setRenderHint(QPainter::SmoothPixmapTransform, true);
    painter->setRenderHint(QPainter::Antialiasing, true);

    for (std::size_t k = 0; k < pages.size(); ++k) {
        if (k > 0 && !printer->newPage()) break;

        const int pageIndex = pages[k];
        pw::PageInfo info;
        if (!doc_->pageInfo(pageIndex, &info).ok()) continue;
        if (info.widthPt <= 0.0 || info.heightPt <= 0.0) continue;

        const double wpx = info.widthPt * ptToPx;
        const double hpx = info.heightPt * ptToPx;

        double factor = 1.0;
        bool rotate = false;
        if (scaleMode == 0) {
            // 适合可打印区域：正放和转 90° 各算一次，自动旋转打开时取占得更大的那个
            const double fitNormal = std::min(printable.width() / wpx, printable.height() / hpx);
            const double fitRotated = std::min(printable.width() / hpx, printable.height() / wpx);
            if (autoRotate && fitRotated > fitNormal * 1.005) {
                rotate = true;
                factor = fitRotated;
            } else {
                factor = fitNormal;
            }
        } else if (scaleMode == 1) {
            factor = 1.0;
            if (autoRotate && (wpx > printable.width() || hpx > printable.height())) {
                rotate = (hpx <= printable.width() && wpx <= printable.height());
            }
        } else {
            factor = qBound(0.05, percent, 8.0);
            if (autoRotate && (wpx * factor > printable.width() || hpx * factor > printable.height())) {
                rotate = (hpx * factor <= printable.width() && wpx * factor <= printable.height());
            }
        }

        double zoom = ptToPx * factor;
        if (previewing) {
            const double longSide = qMax(info.widthPt, info.heightPt) * zoom;
            if (longSide > kPreviewMaxSide) zoom *= kPreviewMaxSide / longSide;
        }

        pw::RasterImage image;
        if (!doc_->renderPage(pageIndex, static_cast<float>(zoom), &image).ok() || image.empty()) {
            continue;
        }

        const QImage qimage(image.rgba.data(), image.width, image.height, image.width * 4,
                            QImage::Format_RGBA8888);

        // 目标尺寸按页面的 pt 尺寸算（不是按位图像素）：预览时位图被压到 2000px 以内，
        // 仍然要铺满页面应有的尺寸，否则预览会又小又糊。
        const double targetW = info.widthPt * ptToPx * factor;
        const double targetH = info.heightPt * ptToPx * factor;

        painter->save();
        painter->setClipRect(printable);
        const QPointF center = printable.center();
        painter->translate(center);
        if (rotate) {
            // 转 90° 之后 x 轴对着页面的高：交换目标宽高，才能铺满整页
            painter->rotate(90.0);
            painter->drawImage(QRectF(-targetH / 2.0, -targetW / 2.0, targetH, targetW), qimage);
        } else {
            painter->drawImage(QRectF(-targetW / 2.0, -targetH / 2.0, targetW, targetH), qimage);
        }
        painter->restore();
    }
}
