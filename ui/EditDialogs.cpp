#include "EditDialogs.h"
#include "I18nUi.h"

#include <filesystem>
#include <algorithm>
#include <map>
#include <vector>

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCursor>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QStatusBar>
#include <QStringConverter>
#include <QTableWidget>
#include <QTabWidget>
#include <QTextStream>
#include <QTimer>
#include <QToolTip>
#include <QUuid>
#include <QVBoxLayout>

#include "DialogCommon.h"
#include "PdfViewWidget.h"
#include "jianxpdf/path_util.hpp"

namespace {

QDoubleSpinBox* coordSpin(QWidget* parent) {
    auto* s = new QDoubleSpinBox(parent);
    s->setRange(0.0, 5000.0);
    s->setDecimals(1);
    s->setSingleStep(5.0);
    s->setValue(0.0);
    s->setMaximumWidth(90);
    return s;
}

// 一行 "左上 x0/y0 → 右下 x1/y1" 的坐标输入；prefix 决定控件 objectName（冒烟测试要按名字取）
void buildRectRow(QHBoxLayout* row, QWidget* parent, QDoubleSpinBox** a, QDoubleSpinBox** b,
                  QDoubleSpinBox** c, QDoubleSpinBox** d, const char* prefix = "rect") {
    *a = coordSpin(parent);
    *b = coordSpin(parent);
    *c = coordSpin(parent);
    *d = coordSpin(parent);
    (*a)->setObjectName(QStringLiteral("%1X0").arg(QString::fromUtf8(prefix)));
    (*b)->setObjectName(QStringLiteral("%1Y0").arg(QString::fromUtf8(prefix)));
    (*c)->setObjectName(QStringLiteral("%1X1").arg(QString::fromUtf8(prefix)));
    (*d)->setObjectName(QStringLiteral("%1Y1").arg(QString::fromUtf8(prefix)));
    row->addWidget(new QLabel(TR("左上"), parent));
    row->addWidget(*a);
    row->addWidget(*b);
    row->addWidget(new QLabel(TR("右下"), parent));
    row->addWidget(*c);
    row->addWidget(*d);
    row->addStretch(1);
}

const char* const kColors[] = {"#FFD400", "#FF0000", "#00A000", "#0060D0", "#8000C0", "#000000"};

QComboBox* colorCombo(QWidget* parent) {
    auto* c = new QComboBox(parent);
    c->addItem(TR("黄色 #FFD400"), QStringLiteral("#FFD400"));
    c->addItem(TR("红色 #FF0000"), QStringLiteral("#FF0000"));
    c->addItem(TR("绿色 #00A000"), QStringLiteral("#00A000"));
    c->addItem(TR("蓝色 #0060D0"), QStringLiteral("#0060D0"));
    c->addItem(TR("紫色 #8000C0"), QStringLiteral("#8000C0"));
    c->addItem(TR("黑色 #000000"), QStringLiteral("#000000"));
    return c;
}

pw::RectD rectOf(double x0, double y0, double x1, double y1) {
    pw::RectD r;
    r.x0 = x0;
    r.y0 = y0;
    r.x1 = x1;
    r.y1 = y1;
    return r;
}

// 批注草稿：先写到临时目录，用户按 Ctrl+S 才落盘到真正的目标文件。
// 不直接写目标文件，连续加多条时只动草稿，原文件始终是完整的。
QString annotDraftOutput(const QString& saveTarget) {
    const QString dir = QDir(QDir::tempPath()).filePath(QStringLiteral("JianxPdf-annot"));
    QDir().mkpath(dir);
    QString stem = QFileInfo(saveTarget).completeBaseName();
    if (stem.isEmpty()) stem = QStringLiteral("document");
    const QString name =
        QStringLiteral("%1-%2.pdf").arg(stem, QUuid::createUuid().toString(QUuid::WithoutBraces));
    return QDir(dir).filePath(name);
}

}  // namespace

// ===========================================================================
// 批注窗口
// ===========================================================================

AnnotDialog::AnnotDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                         PdfViewWidget* viewer, QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source), saveTarget_(source),
      viewer_(viewer) {
    setWindowTitle(TR("注释批注 — %1").arg(QFileInfo(source_).fileName()));
    resize(700, 720);

    auto* root = new QVBoxLayout(this);
    form_ = new QFormLayout();
    auto* form = form_;

    kind_ = new QComboBox(this);
    kind_->setObjectName(QStringLiteral("annotKind"));
    kind_->addItem(TR("高亮"), int(pw::AnnotKind::Highlight));
    kind_->addItem(TR("下划线"), int(pw::AnnotKind::Underline));
    kind_->addItem(TR("删除线"), int(pw::AnnotKind::StrikeOut));
    kind_->addItem(TR("波浪线"), int(pw::AnnotKind::Squiggly));
    kind_->addItem(TR("便签"), int(pw::AnnotKind::Note));
    kind_->addItem(TR("文本框"), int(pw::AnnotKind::FreeText));
    kind_->addItem(TR("手绘标记"), int(pw::AnnotKind::Ink));
    kind_->addItem(TR("矩形"), int(pw::AnnotKind::Square));
    kind_->addItem(TR("圆形"), int(pw::AnnotKind::Circle));
    kind_->addItem(TR("线条"), int(pw::AnnotKind::Line));
    kind_->addItem(TR("印章"), int(pw::AnnotKind::Stamp));
    form->addRow(TR("类型"), kind_);

    text_ = new QPlainTextEdit(this);
    text_->setObjectName(QStringLiteral("annotText"));
    text_->setPlaceholderText(TR("便签 / 文本框的内容（其它类型忽略）"));
    text_->setPlainText(TR("这里是批注"));
    text_->setMaximumHeight(64);
    form->addRow(TR("内容"), text_);

    color_ = colorCombo(this);
    color_->setObjectName(QStringLiteral("annotColor"));
    form->addRow(TR("颜色"), color_);

    fill_ = new QComboBox(this);
    fill_->setObjectName(QStringLiteral("annotFill"));
    fill_->addItem(TR("不填充"), QString());
    fill_->addItem(TR("白色 #FFFFFF"), QStringLiteral("#FFFFFF"));
    fill_->addItem(TR("浅黄 #FFF3B0"), QStringLiteral("#FFF3B0"));
    fill_->addItem(TR("浅红 #FFD6D6"), QStringLiteral("#FFD6D6"));
    fill_->addItem(TR("浅绿 #D6F0D6"), QStringLiteral("#D6F0D6"));
    fill_->addItem(TR("浅蓝 #D6E4FF"), QStringLiteral("#D6E4FF"));
    form->addRow(TR("填充"), fill_);

    border_ = new QDoubleSpinBox(this);
    border_->setObjectName(QStringLiteral("annotBorder"));
    border_->setRange(0.0, 20.0);
    border_->setSingleStep(0.5);
    border_->setDecimals(1);
    border_->setValue(2.0);
    form->addRow(TR("线宽(pt)"), border_);

    opacity_ = new QDoubleSpinBox(this);
    opacity_->setRange(0.1, 1.0);
    opacity_->setSingleStep(0.05);
    opacity_->setDecimals(2);
    opacity_->setValue(1.0);
    form->addRow(TR("不透明度"), opacity_);

    author_ = new QLineEdit(this);
    author_->setText(QStringLiteral("JianxPdf"));
    form->addRow(TR("作者"), author_);

    auto* stampRow = new QHBoxLayout();
    stamp_ = new QLineEdit(this);
    stamp_->setObjectName(QStringLiteral("annotStamp"));
    stamp_->setText(TR("已批准"));
    stamp_->setPlaceholderText(TR("已批准 / 草稿 / 机密 / 最终版 / 自定义章面文字"));
    stampRow->addWidget(stamp_, 1);
    stampRow_ = new QWidget(this);
    stampRow_->setLayout(stampRow);
    form->addRow(TR("印章"), stampRow_);

    auto* stampImageRow = new QHBoxLayout();
    stampImage_ = new QLineEdit(this);
    stampImage_->setObjectName(QStringLiteral("annotStampImage"));
    stampImage_->setPlaceholderText(TR("可选：用图片做章面（PNG 透明底最好）"));
    stampBrowse_ = new QPushButton(TR("浏览…"), this);
    stampBrowse_->setObjectName(QStringLiteral("annotStampBrowse"));
    stampImageRow->addWidget(stampImage_, 1);
    stampImageRow->addWidget(stampBrowse_);
    stampImageRow_ = new QWidget(this);
    stampImageRow_->setLayout(stampImageRow);
    form->addRow(TR("印章图"), stampImageRow_);

    auto* pageRow = new QHBoxLayout();
    pageRow->addWidget(new QLabel(TR("页码"), this));
    page_ = new QSpinBox(this);
    page_->setObjectName(QStringLiteral("annotPage"));
    page_->setRange(1, 9999);
    page_->setValue(1);
    pageRow->addWidget(page_);
    pageRow->addStretch(1);
    form->addRow(TR("位置"), pageRow);

    auto* rectRow = new QHBoxLayout();
    buildRectRow(rectRow, this, &x0_, &y0_, &x1_, &y1_, "annot");
    // 矩形右边直接给一个框选按钮：不用先跑到「位置」那行再点
    auto* pick = new QPushButton(TR("框选"), this);
    pick->setObjectName(QStringLiteral("annotPick"));
    pick->setToolTip(TR("在预览里拖一个框，把区域填进左边四个坐标"));
    rectRow->addWidget(pick);
    form->addRow(TR("矩形(pt)"), rectRow);

    auto* lineRow = new QHBoxLayout();
    lx0_ = coordSpin(this);
    ly0_ = coordSpin(this);
    lx1_ = coordSpin(this);
    ly1_ = coordSpin(this);
    lx0_->setObjectName(QStringLiteral("annotLX0"));
    ly0_->setObjectName(QStringLiteral("annotLY0"));
    lx1_->setObjectName(QStringLiteral("annotLX1"));
    ly1_->setObjectName(QStringLiteral("annotLY1"));
    lineRow->addWidget(new QLabel(TR("起点"), this));
    lineRow->addWidget(lx0_);
    lineRow->addWidget(ly0_);
    lineRow->addWidget(new QLabel(TR("终点"), this));
    lineRow->addWidget(lx1_);
    lineRow->addWidget(ly1_);
    lineRow->addStretch(1);
    lineRow_ = new QWidget(this);
    lineRow_->setLayout(lineRow);
    form->addRow(TR("线条端点"), lineRow_);

    auto* inkRow = new QHBoxLayout();
    inkPick_ = new QPushButton(TR("在预览里手绘"), this);
    inkPick_->setObjectName(QStringLiteral("annotInkPick"));
    inkRow->addWidget(inkPick_);
    inkRow->addStretch(1);
    inkRow_ = new QWidget(this);
    inkRow_->setLayout(inkRow);
    form->addRow(TR("手绘"), inkRow_);
    root->addLayout(form);

    hint_ = new QLabel(
        TR("坐标是页面左上原点、y 向下的 pt；点「框选」可以直接在预览里拉一个区域。\n"
           "加完不会马上保存：可以接着框下一处，最后按 Ctrl+S 统一保存。"),
        this);
    hint_->setStyleSheet(QStringLiteral("color:#666;"));
    root->addWidget(hint_);
    root->addStretch(1);

    auto* btnRow = new QHBoxLayout();
    auto* applyBtn = new QPushButton(TR("添加批注"), this);
    applyBtn->setObjectName(QStringLiteral("annotApply"));
    btnRow->addStretch(1);
    btnRow->addWidget(applyBtn);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(pick, &QPushButton::clicked, this, &AnnotDialog::pickSelection);
    connect(inkPick_, &QPushButton::clicked, this, &AnnotDialog::pickInk);
    connect(stampBrowse_, &QPushButton::clicked, this, &AnnotDialog::browseStampImage);
    connect(kind_, &QComboBox::currentIndexChanged, this, &AnnotDialog::onKindChanged);
    connect(applyBtn, &QPushButton::clicked, this, &AnnotDialog::apply);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
    if (viewer_ != nullptr) {
        connect(viewer_, &PdfViewWidget::rectSelected, this, &AnnotDialog::fillFromSelection);
        connect(viewer_, &PdfViewWidget::inkDrawn, this, &AnnotDialog::fillFromInk);
    }
    onKindChanged();
}

void AnnotDialog::onKindChanged() {
    const auto kind = static_cast<pw::AnnotKind>(kind_->currentData().toInt());
    const bool needText = (kind == pw::AnnotKind::Note || kind == pw::AnnotKind::FreeText ||
                           kind == pw::AnnotKind::Stamp);
    const bool needFill = (kind == pw::AnnotKind::Square || kind == pw::AnnotKind::Circle);
    const bool needBorder = (kind == pw::AnnotKind::Square || kind == pw::AnnotKind::Circle ||
                             kind == pw::AnnotKind::Line || kind == pw::AnnotKind::Ink);
    const bool needStamp = (kind == pw::AnnotKind::Stamp);
    const bool needLine = (kind == pw::AnnotKind::Line);
    const bool needInk = (kind == pw::AnnotKind::Ink);
    text_->setEnabled(needText);
    fill_->setEnabled(needFill);
    border_->setEnabled(needBorder);
    stamp_->setEnabled(needStamp);
    stampImage_->setEnabled(needStamp);
    stampBrowse_->setEnabled(needStamp);
    lx0_->setEnabled(needLine);
    ly0_->setEnabled(needLine);
    lx1_->setEnabled(needLine);
    ly1_->setEnabled(needLine);
    inkPick_->setEnabled(needInk);
    // 不相关的行直接收起来，别让 11 种类型都摆一屏用不上的字段
    auto showRow = [this](QWidget* field, bool on) {
        if (field == nullptr) return;
        if (form_ != nullptr) {
            if (QWidget* label = form_->labelForField(field)) label->setVisible(on);
        }
        field->setVisible(on);
    };
    showRow(fill_, needFill);
    showRow(border_, needBorder);
    showRow(stamp_, needStamp);
    showRow(stampRow_, needStamp);
    showRow(stampImageRow_, needStamp);
    showRow(lineRow_, needLine);
    showRow(inkRow_, needInk);
    if (!needLine) {
        // 不给端点就走矩形的对角线
        lx0_->setValue(0.0);
        ly0_->setValue(0.0);
        lx1_->setValue(0.0);
        ly1_->setValue(0.0);
    }
}

void AnnotDialog::pickInk() {
    if (!enterInkPickMode(this, viewer_, &picking_, source_)) return;
}

void AnnotDialog::browseStampImage() {
    const QString path = QFileDialog::getOpenFileName(this, TR("选印章图片"), QString(),
                                                      TR("图片 (*.png *.jpg *.jpeg *.bmp);;所有文件 (*.*)"));
    if (!path.isEmpty()) stampImage_->setText(path);
}

void AnnotDialog::fillFromInk(int page, const QVector<QPointF>& points) {
    if (!picking_) return;
    if (points.size() < 2) {
        finishPickMode(this, viewer_, &picking_);
        return;
    }
    inkPoints_.clear();
    double x0 = points.first().x(), y0 = points.first().y();
    double x1 = x0, y1 = y0;
    for (const QPointF& p : points) {
        pw::PointD pt;
        pt.x = p.x();
        pt.y = p.y();
        inkPoints_.push_back(pt);
        x0 = std::min(x0, pt.x);
        y0 = std::min(y0, pt.y);
        x1 = std::max(x1, pt.x);
        y1 = std::max(y1, pt.y);
    }
    page_->setValue(page);
    x0_->setValue(x0 - 1.0);
    y0_->setValue(y0 - 1.0);
    x1_->setValue(x1 + 1.0);
    y1_->setValue(y1 + 1.0);
    hint_->setText(TR("已取到手绘轨迹：%1 个点，第 %2 页").arg(inkPoints_.size()).arg(page));
    finishPickMode(this, viewer_, &picking_);
}

void AnnotDialog::pickSelection() {
    enterPickMode(this, viewer_, &picking_, source_);
}

void AnnotDialog::fillFromSelection(int page, QRectF rect) {
    if (!picking_) return;
    page_->setValue(page);
    x0_->setValue(rect.left());
    y0_->setValue(rect.top());
    x1_->setValue(rect.right());
    y1_->setValue(rect.bottom());
    hint_->setText(TR("已取到第 %1 页的选区：%2,%3 → %4,%5")
                       .arg(page)
                       .arg(rect.left(), 0, 'f', 1)
                       .arg(rect.top(), 0, 'f', 1)
                       .arg(rect.right(), 0, 'f', 1)
                       .arg(rect.bottom(), 0, 'f', 1));
    finishPickMode(this, viewer_, &picking_);
}

void AnnotDialog::apply() {
    pw::AnnotSpec spec;
    spec.kind = static_cast<pw::AnnotKind>(kind_->currentData().toInt());
    spec.page = page_->value() - 1;  // 界面 1 基、core 0 基
    spec.rect = rectOf(x0_->value(), y0_->value(), x1_->value(), y1_->value());
    if (spec.kind == pw::AnnotKind::Ink && inkPoints_.size() >= 2) {
        // 用过预览手绘：直接用手绘轨迹的包围盒，不再受坐标框约束
        double ix0 = inkPoints_.front().x, iy0 = inkPoints_.front().y;
        double ix1 = ix0, iy1 = iy0;
        for (const pw::PointD& p : inkPoints_) {
            ix0 = std::min(ix0, p.x);
            iy0 = std::min(iy0, p.y);
            ix1 = std::max(ix1, p.x);
            iy1 = std::max(iy1, p.y);
        }
        spec.rect = rectOf(ix0 - 1.0, iy0 - 1.0, ix1 + 1.0, iy1 + 1.0);
    }
    if (spec.rect.empty()) {
        QMessageBox::information(this, TR("选区太小"),
                                 TR("先框选或手输一个不小于 0.5pt 的矩形。"));
        return;
    }
    spec.text = text_->toPlainText().toStdString();
    spec.colorHex = color_->currentData().toString().toStdString();
    spec.author = author_->text().trimmed().toStdString();
    spec.opacity = opacity_->value();
    spec.borderWidth = border_->value();
    const QString fillHex = fill_->currentData().toString();
    if (!fillHex.isEmpty()) spec.fillColorHex = fillHex.toStdString();
    if (spec.kind == pw::AnnotKind::Stamp) {
        spec.stampName = stamp_->text().trimmed().toStdString();
        const QString image = stampImage_->text().trimmed();
        if (!image.isEmpty()) spec.stampImage = pw::fsPath(image.toUtf8().toStdString());
        if (spec.text.empty()) spec.text = spec.stampName;
    }
    if (spec.kind == pw::AnnotKind::Line) {
        // 端点全 0 表示没填，交给 core 取矩形对角线
        const double lx0 = lx0_->value(), ly0 = ly0_->value();
        const double lx1 = lx1_->value(), ly1 = ly1_->value();
        if (lx0 != 0.0 || ly0 != 0.0 || lx1 != 0.0 || ly1 != 0.0) {
            spec.lineStart.x = lx0;
            spec.lineStart.y = ly0;
            spec.lineEnd.x = lx1;
            spec.lineEnd.y = ly1;
        }
    }
    if (spec.kind == pw::AnnotKind::Ink) {
        if (inkPoints_.size() >= 2) {
            spec.inkPaths.push_back(inkPoints_);
        } else {
            // 没手绘就沿矩形画一条波浪折线，至少能看出是一条"手写痕迹"
            std::vector<pw::PointD> pts;
            const int steps = 6;
            for (int i = 0; i <= steps; ++i) {
                pw::PointD p;
                p.x = spec.rect.x0 + spec.rect.width() * i / steps;
                p.y = spec.rect.y0 + spec.rect.height() * (i % 2 == 0 ? 0.75 : 0.25);
                pts.push_back(p);
            }
            spec.inkPaths.push_back(pts);
        }
    }

    // 先写临时草稿：加多条批注时不碰原文件，也不弹“另存为”，最后统一保存
    const QString target = saveTarget_.isEmpty() ? source_ : saveTarget_;
    const QString out = annotDraftOutput(target);

    QApplication::setOverrideCursor(Qt::WaitCursor);
    std::vector<pw::AnnotSpec> specs{spec};
    const pw::Status st = backend_->annotate(pw::fsPath(source_.toUtf8().toStdString()),
                                             pw::fsPath(out.toUtf8().toStdString()), specs);
    QApplication::restoreOverrideCursor();

    if (!st.ok()) {
        QMessageBox::warning(this, TR("加批注失败"),
                             QString::fromStdString(st.toString()));
        return;
    }
    // 后续批注叠在这份草稿上；保存目标不变
    source_ = out;
    inkPoints_.clear();
    hint_->setText(TR("第 %1 页的%2已加进草稿（尚未保存）。可以继续框选添加，"
                      "最后按 Ctrl+S 统一保存。")
                       .arg(page_->value())
                       .arg(kind_->currentText()));
    emit logMessage(TR("已添加批注（%1，第 %2 页），尚未保存")
                        .arg(kind_->currentText())
                        .arg(page_->value()));
    emit annotAdded(target, out, page_->value());
}

// ===========================================================================
// 批注管理窗口
// ===========================================================================

namespace {

// 让颜色下拉尽量落在已有的那一项上（没有同色就退回第一项）
void selectComboData(QComboBox* combo, const QString& data) {
    const int index = combo->findData(data.toLower());
    if (index >= 0) {
        combo->setCurrentIndex(index);
        return;
    }
    for (int i = 0; i < combo->count(); ++i) {
        if (combo->itemData(i).toString().compare(data, Qt::CaseInsensitive) == 0) {
            combo->setCurrentIndex(i);
            return;
        }
    }
    // 文档里的颜色不在预设列表里：临时加一项，别让人看到"红色批注显示成黄色"
    if (!data.isEmpty()) {
        combo->addItem(data, data);
        combo->setCurrentIndex(combo->count() - 1);
    } else {
        combo->setCurrentIndex(0);
    }
}

QString annotKindDisplay(pw::AnnotKind kind) {
    switch (kind) {
        case pw::AnnotKind::Highlight: return TR("高亮");
        case pw::AnnotKind::Underline: return TR("下划线");
        case pw::AnnotKind::StrikeOut: return TR("删除线");
        case pw::AnnotKind::Squiggly: return TR("波浪线");
        case pw::AnnotKind::Note: return TR("便签");
        case pw::AnnotKind::FreeText: return TR("文本框");
        case pw::AnnotKind::Ink: return TR("手绘标记");
        case pw::AnnotKind::Square: return TR("矩形");
        case pw::AnnotKind::Circle: return TR("圆形");
        case pw::AnnotKind::Line: return TR("线条");
        case pw::AnnotKind::Stamp: return TR("印章");
        default: return TR("未知批注");
    }
}

}  // namespace

AnnotManagerDialog::AnnotManagerDialog(std::shared_ptr<pw::IPdfBackend> backend,
                                       const QString& source, PdfViewWidget* viewer,
                                       QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source), viewer_(viewer) {
    setWindowTitle(TR("批注管理 — %1").arg(QFileInfo(source_).fileName()));
    resize(760, 620);

    auto* root = new QVBoxLayout(this);
    summary_ = new QLabel(TR("正在读取批注…"), this);
    summary_->setObjectName(QStringLiteral("annotManagerSummary"));
    root->addWidget(summary_);

    table_ = new QTableWidget(this);
    table_->setObjectName(QStringLiteral("annotManagerTable"));
    table_->setColumnCount(5);
    table_->setHorizontalHeaderLabels(
        {TR("id"), TR("页"), TR("类型"), TR("位置"), TR("内容")});
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->verticalHeader()->setVisible(false);
    root->addWidget(table_, 1);

    auto* form = new QFormLayout();
    form_ = form;
    text_ = new QPlainTextEdit(this);
    text_->setObjectName(QStringLiteral("annotManagerText"));
    text_->setMaximumHeight(70);
    form->addRow(TR("内容"), text_);

    color_ = colorCombo(this);
    color_->setObjectName(QStringLiteral("annotManagerColor"));
    form->addRow(TR("颜色"), color_);

    fill_ = new QComboBox(this);
    fill_->setObjectName(QStringLiteral("annotManagerFill"));
    fill_->addItem(TR("不填充"), QString());
    fill_->addItem(TR("白色 #FFFFFF"), QStringLiteral("#FFFFFF"));
    fill_->addItem(TR("浅黄 #FFF3B0"), QStringLiteral("#FFF3B0"));
    fill_->addItem(TR("浅红 #FFD6D6"), QStringLiteral("#FFD6D6"));
    fill_->addItem(TR("浅绿 #D6F0D6"), QStringLiteral("#D6F0D6"));
    fill_->addItem(TR("浅蓝 #D6E4FF"), QStringLiteral("#D6E4FF"));
    form->addRow(TR("填充"), fill_);

    opacity_ = new QDoubleSpinBox(this);
    opacity_->setObjectName(QStringLiteral("annotManagerOpacity"));
    opacity_->setRange(0.1, 1.0);
    opacity_->setSingleStep(0.05);
    opacity_->setDecimals(2);
    opacity_->setValue(1.0);
    form->addRow(TR("不透明度"), opacity_);

    border_ = new QDoubleSpinBox(this);
    border_->setObjectName(QStringLiteral("annotManagerBorder"));
    border_->setRange(0.0, 20.0);
    border_->setSingleStep(0.5);
    border_->setDecimals(1);
    form->addRow(TR("线宽(pt)"), border_);

    stamp_ = new QLineEdit(this);
    stamp_->setObjectName(QStringLiteral("annotManagerStamp"));
    form->addRow(TR("印章"), stamp_);

    auto* rectRow = new QHBoxLayout();
    buildRectRow(rectRow, this, &x0_, &y0_, &x1_, &y1_, "annotManager");
    form->addRow(TR("矩形(pt)"), rectRow);
    root->addLayout(form);

    editHint_ = new QLabel(
        TR("选中一行后改上面的字段，再点「修改并另存为…」；删除会另存成新文件，原文件不动。"), this);
    editHint_->setStyleSheet(QStringLiteral("color:#666;"));
    root->addWidget(editHint_);

    auto* btnRow = new QHBoxLayout();
    auto* reloadBtn = new QPushButton(TR("刷新"), this);
    reloadBtn->setObjectName(QStringLiteral("annotManagerReload"));
    auto* jumpBtn = new QPushButton(TR("跳到该批注"), this);
    jumpBtn->setObjectName(QStringLiteral("annotManagerJump"));
    auto* applyBtn = new QPushButton(TR("修改并另存为…"), this);
    applyBtn->setObjectName(QStringLiteral("annotManagerApply"));
    auto* deleteBtn = new QPushButton(TR("删除选中并另存为…"), this);
    deleteBtn->setObjectName(QStringLiteral("annotManagerDelete"));
    btnRow->addWidget(reloadBtn);
    btnRow->addWidget(jumpBtn);
    btnRow->addStretch(1);
    btnRow->addWidget(applyBtn);
    btnRow->addWidget(deleteBtn);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(reloadBtn, &QPushButton::clicked, this, &AnnotManagerDialog::reload);
    connect(jumpBtn, &QPushButton::clicked, this, &AnnotManagerDialog::jumpToSelected);
    connect(applyBtn, &QPushButton::clicked, this, &AnnotManagerDialog::applyEdits);
    connect(deleteBtn, &QPushButton::clicked, this, &AnnotManagerDialog::deleteSelected);
    connect(table_, &QTableWidget::itemSelectionChanged, this,
            &AnnotManagerDialog::onSelectionChanged);
    connect(table_, &QTableWidget::cellDoubleClicked, this, &AnnotManagerDialog::jumpToSelected);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);

    reload();
}

void AnnotManagerDialog::reload() {
    items_.clear();
    table_->setRowCount(0);
    if (!backend_) {
        summary_->setText(TR("PDF 后端不可用"));
        return;
    }
    auto listed = backend_->listAnnotations(pw::fsPath(source_.toUtf8().toStdString()), -1);
    if (!listed.ok()) {
        summary_->setText(TR("读取批注失败：%1").arg(QString::fromStdString(listed.status().toString())));
        return;
    }
    items_ = listed.value();
    table_->setRowCount(static_cast<int>(items_.size()));
    for (int row = 0; row < static_cast<int>(items_.size()); ++row) {
        const pw::AnnotInfo& a = items_[static_cast<std::size_t>(row)];
        auto set = [&](int col, const QString& text) {
            auto* item = new QTableWidgetItem(text);
            item->setData(Qt::UserRole, a.id);
            table_->setItem(row, col, item);
        };
        set(0, QString::number(a.id));
        set(1, QString::number(a.page + 1));
        set(2, annotKindDisplay(a.kind));
        set(3, QStringLiteral("%1,%2 → %3,%4")
                   .arg(a.rect.x0, 0, 'f', 1)
                   .arg(a.rect.y0, 0, 'f', 1)
                   .arg(a.rect.x1, 0, 'f', 1)
                   .arg(a.rect.y1, 0, 'f', 1));
        set(4, QString::fromStdString(a.text));
    }
    table_->resizeColumnsToContents();
    summary_->setText(TR("共 %1 条批注").arg(static_cast<int>(items_.size())));
    if (!items_.empty()) {
        table_->selectRow(0);
    } else {
        onSelectionChanged();
    }
}

void AnnotManagerDialog::onSelectionChanged() {
    const int row = table_->currentRow();
    if (row < 0 || row >= static_cast<int>(items_.size())) {
        editHint_->setText(TR("先在上面选中一条批注。"));
        text_->setEnabled(false);
        text_->clear();
        if (form_ != nullptr) {
            form_->setRowVisible(fill_, false);
            form_->setRowVisible(border_, false);
            form_->setRowVisible(stamp_, false);
        }
        return;
    }
    const pw::AnnotInfo& a = items_[static_cast<std::size_t>(row)];
    // /Contents 是所有批注类型通用的文字字段：标记类放批注注释，便签/文本框放正文
    text_->setEnabled(true);
    text_->setPlainText(QString::fromStdString(a.text));
    // 只露出这条批注真正有的属性，别让人对着一个灰色“填充”发呆
    const bool hasFill = a.kind == pw::AnnotKind::Square || a.kind == pw::AnnotKind::Circle;
    const bool hasBorder = hasFill || a.kind == pw::AnnotKind::Line || a.kind == pw::AnnotKind::Ink;
    if (form_ != nullptr) {
        form_->setRowVisible(fill_, hasFill);
        form_->setRowVisible(border_, hasBorder);
        form_->setRowVisible(stamp_, a.kind == pw::AnnotKind::Stamp);
    }
    selectComboData(color_, QString::fromStdString(a.colorHex));
    selectComboData(fill_, QString::fromStdString(a.fillColorHex));
    opacity_->setValue(a.opacity > 0.0 ? a.opacity : 1.0);
    border_->setValue(a.borderWidth);
    stamp_->setEnabled(a.kind == pw::AnnotKind::Stamp);
    stamp_->setText(QString::fromStdString(a.stampName));
    x0_->setValue(a.rect.x0);
    y0_->setValue(a.rect.y0);
    x1_->setValue(a.rect.x1);
    y1_->setValue(a.rect.y1);
    editHint_->setText(TR("已选：第 %1 页的%2（id %3）")
                           .arg(a.page + 1)
                           .arg(annotKindDisplay(a.kind))
                           .arg(a.id));
}

void AnnotManagerDialog::jumpToSelected() {
    const int row = table_->currentRow();
    if (row < 0 || row >= static_cast<int>(items_.size())) return;
    if (viewer_ == nullptr || viewer_->currentPath().isEmpty()) {
        QMessageBox::information(this, TR("没有预览"), TR("先在主窗口预览这个 PDF。"));
        return;
    }
    viewer_->showPage(items_[static_cast<std::size_t>(row)].page + 1);
}

void AnnotManagerDialog::applyEdits() {
    const int row = table_->currentRow();
    if (row < 0 || row >= static_cast<int>(items_.size())) {
        QMessageBox::information(this, TR("没有选中批注"), TR("先在列表里点一条批注。"));
        return;
    }
    const pw::AnnotInfo& a = items_[static_cast<std::size_t>(row)];
    pw::AnnotEdit edit;
    edit.id = a.id;
    edit.rectSet = true;
    edit.rect = rectOf(x0_->value(), y0_->value(), x1_->value(), y1_->value());
    if (edit.rect.empty()) {
        QMessageBox::information(this, TR("选区太小"), TR("矩形不能是空的。"));
        return;
    }
    edit.colorSet = true;
    edit.colorHex = color_->currentData().toString().toStdString();
    edit.opacitySet = true;
    edit.opacity = opacity_->value();
    edit.borderWidthSet = true;
    edit.borderWidth = border_->value();
    edit.fillColorSet = true;
    edit.fillColorHex = fill_->currentData().toString().toStdString();
    edit.textSet = true;
    edit.text = text_->toPlainText().toStdString();
    if (a.kind == pw::AnnotKind::Stamp) {
        edit.stampNameSet = true;
        edit.stampName = stamp_->text().trimmed().toStdString();
    }

    const QString out = QFileDialog::getSaveFileName(this, TR("修改批注后另存"),
                                                    suggestPdfOutput(source_, TR("_批注修改")),
                                                    QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const pw::Status st = backend_->updateAnnotations(
        pw::fsPath(source_.toUtf8().toStdString()), pw::fsPath(out.toUtf8().toStdString()),
        {edit});
    QApplication::restoreOverrideCursor();
    if (!st.ok()) {
        QMessageBox::warning(this, TR("修改批注失败"), QString::fromStdString(st.toString()));
        return;
    }
    emit logMessage(TR("已修改批注 #%1 -> %2").arg(a.id).arg(out));
    summary_->setText(TR("已修改批注 #%1 -> %2").arg(a.id).arg(out));
}

void AnnotManagerDialog::deleteSelected() {
    const QList<QTableWidgetSelectionRange> ranges = table_->selectedRanges();
    std::vector<int> ids;
    for (const QTableWidgetSelectionRange& range : ranges) {
        for (int row = range.topRow(); row <= range.bottomRow(); ++row) {
            if (row >= 0 && row < static_cast<int>(items_.size())) {
                ids.push_back(items_[static_cast<std::size_t>(row)].id);
            }
        }
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    if (ids.empty()) {
        QMessageBox::information(this, TR("没有选中批注"), TR("先在列表里选中要删的批注。"));
        return;
    }
    const QString out = QFileDialog::getSaveFileName(this, TR("删除批注后另存"),
                                                    suggestPdfOutput(source_, TR("_批注删除")),
                                                    QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const pw::Status st = backend_->deleteAnnotations(
        pw::fsPath(source_.toUtf8().toStdString()), pw::fsPath(out.toUtf8().toStdString()), ids);
    QApplication::restoreOverrideCursor();
    if (!st.ok()) {
        QMessageBox::warning(this, TR("删除批注失败"), QString::fromStdString(st.toString()));
        return;
    }
    emit logMessage(TR("已删除 %1 条批注 -> %2").arg(ids.size()).arg(out));
    summary_->setText(TR("已删除 %1 条批注 -> %2").arg(ids.size()).arg(out));
}

// ===========================================================================
// 超链接窗口
// ===========================================================================

LinkDialog::LinkDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                       PdfViewWidget* viewer, QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source), viewer_(viewer) {
    setWindowTitle(TR("添加超链接 — %1").arg(QFileInfo(source_).fileName()));
    resize(620, 360);

    auto* root = new QVBoxLayout(this);
    auto* form = new QFormLayout();

    uri_ = new QLineEdit(this);
    uri_->setObjectName(QStringLiteral("linkUri"));
    uri_->setPlaceholderText(TR("https://example.com 或 第3页 / #page=3"));
    uri_->setText(QStringLiteral("https://"));
    form->addRow(TR("目标"), uri_);

    auto* pageRow = new QHBoxLayout();
    pageRow->addWidget(new QLabel(TR("页码"), this));
    page_ = new QSpinBox(this);
    page_->setObjectName(QStringLiteral("linkPage"));
    page_->setRange(1, 9999);
    pageRow->addWidget(page_);
    pageRow->addStretch(1);
    form->addRow(TR("位置"), pageRow);

    auto* rectRow = new QHBoxLayout();
    buildRectRow(rectRow, this, &x0_, &y0_, &x1_, &y1_, "link");
    // 矩形右边直接给一个框选按钮：不用先跑到「位置」那行再点
    auto* pick = new QPushButton(TR("框选"), this);
    pick->setObjectName(QStringLiteral("linkPick"));
    pick->setToolTip(TR("在预览里拖一个框，把区域填进左边四个坐标"));
    rectRow->addWidget(pick);
    form->addRow(TR("矩形(pt)"), rectRow);
    root->addLayout(form);

    hint_ = new QLabel(TR("「第3页」「P3」「3」都会当成页内跳转；其它一律按外链网址。\n"
                          "坐标是页面左上原点、y 向下的 pt；点「框选」可以直接在预览里拉一个区域。"),
                       this);
    hint_->setStyleSheet(QStringLiteral("color:#666;"));
    root->addWidget(hint_);
    root->addStretch(1);

    auto* btnRow = new QHBoxLayout();
    auto* applyBtn = new QPushButton(TR("加链接并另存为…"), this);
    btnRow->addStretch(1);
    btnRow->addWidget(applyBtn);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(pick, &QPushButton::clicked, this, &LinkDialog::pickSelection);
    connect(applyBtn, &QPushButton::clicked, this, &LinkDialog::apply);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
    if (viewer_ != nullptr) {
        connect(viewer_, &PdfViewWidget::rectSelected, this, &LinkDialog::fillFromSelection);
    }
}

void LinkDialog::pickSelection() {
    enterPickMode(this, viewer_, &picking_, source_);
}

void LinkDialog::fillFromSelection(int page, QRectF rect) {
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

void LinkDialog::apply() {
    const QString uri = uri_->text().trimmed();
    if (uri.isEmpty()) {
        QMessageBox::information(this, TR("需要目标"),
                                 TR("填一个网址，或者要跳转的页码（如 第3页）。"));
        return;
    }
    pw::LinkSpec spec;
    spec.page = page_->value() - 1;
    spec.rect = rectOf(x0_->value(), y0_->value(), x1_->value(), y1_->value());
    if (spec.rect.empty()) {
        QMessageBox::information(this, TR("选区太小"), TR("先框选一个区域。"));
        return;
    }
    spec.uri = uri.toStdString();

    const QString out = QFileDialog::getSaveFileName(this, TR("链接输出"),
                                                     suggestPdfOutput(source_, TR("_链接")),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const pw::Status st = backend_->addLink(pw::fsPath(source_.toUtf8().toStdString()),
                                            pw::fsPath(out.toUtf8().toStdString()), spec);
    QApplication::restoreOverrideCursor();
    if (!st.ok()) {
        QMessageBox::warning(this, TR("加链接失败"),
                             QString::fromStdString(st.toString()));
        return;
    }
    emit logMessage(TR("已加超链接（%1） -> %2").arg(uri).arg(out));
}

// ===========================================================================
// 查找替换窗口
// ===========================================================================

FindReplaceDialog::FindReplaceDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                                     QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source) {
    setWindowTitle(TR("查找替换 — %1").arg(QFileInfo(source_).fileName()));
    resize(620, 380);

    auto* root = new QVBoxLayout(this);
    auto* form = new QFormLayout();

    find_ = new QLineEdit(this);
    find_->setObjectName(QStringLiteral("findText"));
    find_->setPlaceholderText(TR("要查找的文字，如 book"));
    form->addRow(TR("查找"), find_);

    replace_ = new QLineEdit(this);
    replace_->setObjectName(QStringLiteral("replaceText"));
    replace_->setPlaceholderText(TR("替换成什么（勾了「只删除」就忽略）"));
    form->addRow(TR("替换为"), replace_);

    auto* optRow = new QHBoxLayout();
    deleteOnly_ = new QCheckBox(TR("只删除（白底盖掉，不写新字）"), this);
    caseSensitive_ = new QCheckBox(TR("区分大小写"), this);
    optRow->addWidget(deleteOnly_);
    optRow->addWidget(caseSensitive_);
    optRow->addStretch(1);
    form->addRow(TR("选项"), optRow);

    auto* styleRow = new QHBoxLayout();
    styleRow->addWidget(new QLabel(TR("字号"), this));
    fontSize_ = new QDoubleSpinBox(this);
    fontSize_->setRange(0.0, 200.0);
    fontSize_->setDecimals(1);
    fontSize_->setSpecialValueText(TR("自适应"));
    fontSize_->setValue(0.0);
    styleRow->addWidget(fontSize_);
    styleRow->addWidget(new QLabel(TR("颜色"), this));
    color_ = colorCombo(this);
    color_->setCurrentIndex(5);  // 黑色
    styleRow->addWidget(color_);
    styleRow->addWidget(new QLabel(TR("最多替换"), this));
    limit_ = new QSpinBox(this);
    limit_->setRange(0, 9999);
    limit_->setSpecialValueText(TR("不限"));
    styleRow->addWidget(limit_);
    styleRow->addStretch(1);
    form->addRow(TR("新字样式"), styleRow);
    root->addLayout(form);

    result_ = new QLabel(TR("先点「查找」，看看这份文档里有多少处。"), this);
    result_->setObjectName(QStringLiteral("findResult"));
    result_->setStyleSheet(QStringLiteral("color:#444;"));
    result_->setWordWrap(true);
    root->addWidget(result_);
    root->addStretch(1);

    auto* btnRow = new QHBoxLayout();
    auto* findBtn = new QPushButton(TR("查找"), this);
    findBtn->setObjectName(QStringLiteral("findPreview"));
    auto* applyBtn = new QPushButton(TR("替换并另存为…"), this);
    applyBtn->setObjectName(QStringLiteral("replaceApply"));
    btnRow->addStretch(1);
    btnRow->addWidget(findBtn);
    btnRow->addWidget(applyBtn);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(findBtn, &QPushButton::clicked, this, &FindReplaceDialog::previewFind);
    connect(applyBtn, &QPushButton::clicked, this, &FindReplaceDialog::applyReplace);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

void FindReplaceDialog::previewFind() {
    const QString needle = find_->text();
    if (needle.isEmpty()) {
        QMessageBox::information(this, TR("需要查找内容"), TR("先填要查找的文字。"));
        return;
    }
    QApplication::setOverrideCursor(Qt::WaitCursor);
    auto hits = backend_->findText(pw::fsPath(source_.toUtf8().toStdString()), needle.toStdString());
    QApplication::restoreOverrideCursor();
    if (!hits.ok()) {
        result_->setText(TR("查找失败：%1").arg(QString::fromStdString(hits.status().toString())));
        return;
    }
    if (hits.value().empty()) {
        result_->setText(TR("没找到「%1」。").arg(needle));
        return;
    }
    std::map<int, int> perPage;
    for (const pw::TextHit& h : hits.value()) perPage[h.page] += 1;
    QString pages;
    for (const auto& kv : perPage) {
        pages += TR("第%1页×%2  ").arg(kv.first + 1).arg(kv.second);
    }
    result_->setText(TR("找到 %1 处：%2").arg(hits.value().size()).arg(pages));
    emit logMessage(TR("查找「%1」命中 %2 处").arg(needle).arg(hits.value().size()));
}

void FindReplaceDialog::applyReplace() {
    const QString needle = find_->text();
    if (needle.isEmpty()) {
        QMessageBox::information(this, TR("需要查找内容"), TR("先填要查找的文字。"));
        return;
    }
    const QString replacement = deleteOnly_->isChecked() ? QString() : replace_->text();
    if (replacement.isEmpty() && !deleteOnly_->isChecked()) {
        QMessageBox::information(this, TR("需要替换内容"),
                                 TR("填替换文字，或勾上「只删除」。"));
        return;
    }
    const QString out = QFileDialog::getSaveFileName(this, TR("替换结果"),
                                                     suggestPdfOutput(source_, TR("_替换")),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    pw::ReplaceOptions opts;
    opts.deleteOnly = deleteOnly_->isChecked();
    opts.fontSize = fontSize_->value();
    opts.colorHex = color_->currentData().toString().toStdString();
    opts.limit = limit_->value();
    opts.caseSensitive = caseSensitive_->isChecked();

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const pw::Status st = backend_->replaceText(
        pw::fsPath(source_.toUtf8().toStdString()), pw::fsPath(out.toUtf8().toStdString()),
        needle.toStdString(), replacement.toStdString(), opts);
    QApplication::restoreOverrideCursor();
    if (!st.ok()) {
        QMessageBox::warning(this, TR("替换失败"), QString::fromStdString(st.toString()));
        return;
    }
    emit logMessage(TR("已替换「%1」%2 -> %3")
                        .arg(needle, deleteOnly_->isChecked() ? TR("（只删除）") : QString())
                        .arg(out));
}

// ===========================================================================
// 替换图片窗口
// ===========================================================================

ReplaceImageDialog::ReplaceImageDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                                       PdfViewWidget* viewer, QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source), viewer_(viewer) {
    setWindowTitle(TR("替换图片 — %1").arg(QFileInfo(source_).fileName()));
    resize(620, 360);

    auto* root = new QVBoxLayout(this);
    auto* form = new QFormLayout();

    auto* imageRow = new QHBoxLayout();
    image_ = new QLineEdit(this);
    image_->setObjectName(QStringLiteral("replaceImage"));
    image_->setPlaceholderText(QStringLiteral("PNG / JPG"));
    auto* browse = new QPushButton(TR("浏览…"), this);
    imageRow->addWidget(image_, 1);
    imageRow->addWidget(browse);
    form->addRow(TR("新图片"), imageRow);

    auto* pageRow = new QHBoxLayout();
    pageRow->addWidget(new QLabel(TR("页码"), this));
    page_ = new QSpinBox(this);
    page_->setObjectName(QStringLiteral("imagePage"));
    page_->setRange(1, 9999);
    pageRow->addWidget(page_);
    auto* pick = new QPushButton(TR("在预览里框选位置"), this);
    pageRow->addWidget(pick);
    pageRow->addStretch(1);
    form->addRow(TR("位置"), pageRow);

    auto* rectRow = new QHBoxLayout();
    buildRectRow(rectRow, this, &x0_, &y0_, &x1_, &y1_, "image");
    form->addRow(TR("矩形(pt)"), rectRow);
    root->addLayout(form);

    hint_ = new QLabel(TR("新图会等比装进这个矩形并居中，原图被白底盖掉。"), this);
    hint_->setStyleSheet(QStringLiteral("color:#666;"));
    root->addWidget(hint_);
    root->addStretch(1);

    auto* btnRow = new QHBoxLayout();
    auto* applyBtn = new QPushButton(TR("替换并另存为…"), this);
    btnRow->addStretch(1);
    btnRow->addWidget(applyBtn);
    root->addLayout(btnRow);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(browse, &QPushButton::clicked, this, &ReplaceImageDialog::pickImage);
    connect(pick, &QPushButton::clicked, this, &ReplaceImageDialog::pickSelection);
    connect(applyBtn, &QPushButton::clicked, this, &ReplaceImageDialog::apply);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
    if (viewer_ != nullptr) {
        connect(viewer_, &PdfViewWidget::rectSelected, this, &ReplaceImageDialog::fillFromSelection);
    }
}

void ReplaceImageDialog::pickImage() {
    const QString file = QFileDialog::getOpenFileName(
        this, TR("选择新图片"), QFileInfo(source_).absolutePath(),
        TR("图片 (*.png *.jpg *.jpeg *.bmp *.tif *.tiff);;所有文件 (*)"));
    if (file.isEmpty()) return;
    image_->setText(file);
    hint_->setText(TR("已选择：%1").arg(QFileInfo(file).fileName()));
}

void ReplaceImageDialog::pickSelection() {
    enterPickMode(this, viewer_, &picking_, source_);
}

void ReplaceImageDialog::fillFromSelection(int page, QRectF rect) {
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

void ReplaceImageDialog::apply() {
    const QString imagePath = image_->text().trimmed();
    if (imagePath.isEmpty() || !QFileInfo::exists(imagePath)) {
        QMessageBox::information(this, TR("需要图片"),
                                 TR("先选一张存在的图片。"));
        return;
    }
    pw::RectD rect = rectOf(x0_->value(), y0_->value(), x1_->value(), y1_->value());
    if (rect.empty()) {
        QMessageBox::information(this, TR("选区太小"), TR("先框选一个区域。"));
        return;
    }
    const QString out = QFileDialog::getSaveFileName(this, TR("替换结果"),
                                                     suggestPdfOutput(source_, TR("_换图")),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const pw::Status st = backend_->replaceImage(
        pw::fsPath(source_.toUtf8().toStdString()), pw::fsPath(out.toUtf8().toStdString()),
        page_->value() - 1, rect, pw::fsPath(imagePath.toUtf8().toStdString()));
    QApplication::restoreOverrideCursor();
    if (!st.ok()) {
        QMessageBox::warning(this, TR("替换图片失败"),
                             QString::fromStdString(st.toString()));
        return;
    }
    emit logMessage(TR("已替换第 %1 页图片 -> %2").arg(page_->value()).arg(out));
}

// ===========================================================================
// 表单处理窗口（填写 / 制作 / 提取）
// ===========================================================================

FormDialog::FormDialog(std::shared_ptr<pw::IPdfBackend> backend, const QString& source,
                       PdfViewWidget* viewer, QWidget* parent)
    : QDialog(parent), backend_(std::move(backend)), source_(source), viewer_(viewer) {
    setWindowTitle(TR("表单处理 — %1").arg(QFileInfo(source_).fileName()));
    resize(720, 520);

    auto* root = new QVBoxLayout(this);
    tabs_ = new QTabWidget(this);
    tabs_->setObjectName(QStringLiteral("formTabs"));

    // ---- 页签一：填写 ----
    auto* fillPage = new QWidget(tabs_);
    auto* fillLayout = new QVBoxLayout(fillPage);
    fillTable_ = new QTableWidget(0, 4, fillPage);
    fillTable_->setObjectName(QStringLiteral("formFillTable"));
    fillTable_->setHorizontalHeaderLabels(
        {TR("字段"), TR("类型"), TR("当前值"), TR("要填成的值")});
    fillTable_->horizontalHeader()->setStretchLastSection(true);
    fillLayout->addWidget(fillTable_, 1);
    auto* fillRow = new QHBoxLayout();
    auto* reload = new QPushButton(TR("读取表单字段"), fillPage);
    auto* fillBtn = new QPushButton(TR("填写并另存为…"), fillPage);
    fillBtn->setObjectName(QStringLiteral("formFillApply"));
    fillRow->addStretch(1);
    fillRow->addWidget(reload);
    fillRow->addWidget(fillBtn);
    fillLayout->addLayout(fillRow);
    fillHint_ = new QLabel(TR("勾选框填 1/0（也认 on/off），下拉填候选项原文。"), fillPage);
    fillHint_->setStyleSheet(QStringLiteral("color:#666;"));
    fillLayout->addWidget(fillHint_);
    tabs_->addTab(fillPage, TR("填写表单"));

    // ---- 页签二：制作 ----
    auto* createPage = new QWidget(tabs_);
    auto* createLayout = new QVBoxLayout(createPage);
    auto* createForm = new QFormLayout();
    fieldName_ = new QLineEdit(createPage);
    fieldName_->setPlaceholderText(TR("如 customer"));
    createForm->addRow(TR("字段名"), fieldName_);
    fieldKind_ = new QComboBox(createPage);
    fieldKind_->addItem(TR("文本"), QStringLiteral("text"));
    fieldKind_->addItem(TR("勾选框"), QStringLiteral("checkbox"));
    fieldKind_->addItem(TR("下拉/列表"), QStringLiteral("choice"));
    createForm->addRow(TR("类型"), fieldKind_);
    fieldOptions_ = new QLineEdit(createPage);
    fieldOptions_->setPlaceholderText(TR("下拉候选项，用 | 分隔：上海|北京|广州"));
    createForm->addRow(TR("候选项"), fieldOptions_);

    auto* pageRow = new QHBoxLayout();
    pageRow->addWidget(new QLabel(TR("页码"), createPage));
    fieldPage_ = new QSpinBox(createPage);
    fieldPage_->setRange(1, 9999);
    pageRow->addWidget(fieldPage_);
    pageRow->addStretch(1);
    createForm->addRow(TR("位置"), pageRow);
    auto* rectRow = new QHBoxLayout();
    buildRectRow(rectRow, createPage, &fieldX0_, &fieldY0_, &fieldX1_, &fieldY1_, "form");
    // 矩形右边直接给一个框选按钮：不用先跑到「位置」那行再点
    auto* pick = new QPushButton(TR("框选"), createPage);
    pick->setObjectName(QStringLiteral("formPick"));
    pick->setToolTip(TR("在预览里拖一个框，把区域填进左边四个坐标"));
    rectRow->addWidget(pick);
    createForm->addRow(TR("矩形(pt)"), rectRow);
    createLayout->addLayout(createForm);

    auto* specRow = new QHBoxLayout();
    auto* addSpec = new QPushButton(TR("添加这个字段"), createPage);
    auto* delSpec = new QPushButton(TR("移除选中"), createPage);
    specRow->addStretch(1);
    specRow->addWidget(addSpec);
    specRow->addWidget(delSpec);
    createLayout->addLayout(specRow);

    specList_ = new QListWidget(createPage);
    specList_->setObjectName(QStringLiteral("formSpecList"));
    createLayout->addWidget(specList_, 1);
    auto* createRow = new QHBoxLayout();
    auto* createBtn = new QPushButton(TR("生成表单并另存为…"), createPage);
    createBtn->setObjectName(QStringLiteral("formCreateApply"));
    createRow->addStretch(1);
    createRow->addWidget(createBtn);
    createLayout->addLayout(createRow);
    tabs_->addTab(createPage, TR("制作表单"));

    // ---- 页签三：提取 ----
    auto* extractPage = new QWidget(tabs_);
    auto* extractLayout = new QVBoxLayout(extractPage);
    extractTable_ = new QTableWidget(0, 5, extractPage);
    extractTable_->setObjectName(QStringLiteral("formExtractTable"));
    extractTable_->setHorizontalHeaderLabels({TR("字段"), TR("类型"),
                                              TR("值"), TR("页"),
                                              TR("位置")});
    extractTable_->horizontalHeader()->setStretchLastSection(true);
    extractLayout->addWidget(extractTable_, 1);
    auto* extractRow = new QHBoxLayout();
    auto* refresh = new QPushButton(TR("刷新"), extractPage);
    auto* csv = new QPushButton(TR("导出 CSV…"), extractPage);
    csv->setObjectName(QStringLiteral("formCsv"));
    extractRow->addStretch(1);
    extractRow->addWidget(refresh);
    extractRow->addWidget(csv);
    extractLayout->addLayout(extractRow);
    tabs_->addTab(extractPage, TR("提取数据"));

    root->addWidget(tabs_, 1);
    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, this);
    box->button(QDialogButtonBox::Close)->setText(TR("关闭"));
    root->addWidget(box);

    connect(reload, &QPushButton::clicked, this, &FormDialog::reloadFields);
    connect(fillBtn, &QPushButton::clicked, this, &FormDialog::fillForm);
    connect(addSpec, &QPushButton::clicked, this, &FormDialog::addFieldSpec);
    connect(delSpec, &QPushButton::clicked, this, &FormDialog::removeFieldSpec);
    connect(createBtn, &QPushButton::clicked, this, &FormDialog::createForm);
    connect(refresh, &QPushButton::clicked, this, &FormDialog::reloadFields);
    connect(csv, &QPushButton::clicked, this, &FormDialog::exportCsv);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(pick, &QPushButton::clicked, this, [this]() {
        enterPickMode(this, viewer_, &picking_, source_);
    });
    if (viewer_ != nullptr) {
        connect(viewer_, &PdfViewWidget::rectSelected, this, [this](int page, QRectF rect) {
            if (!picking_) return;
            fieldPage_->setValue(page);
            fieldX0_->setValue(rect.left());
            fieldY0_->setValue(rect.top());
            fieldX1_->setValue(rect.right());
            fieldY1_->setValue(rect.bottom());
            if (fillHint_ != nullptr) {
                fillHint_->setText(TR("已取到第 %1 页的选区：%2,%3 → %4,%5")
                                       .arg(page)
                                       .arg(rect.left(), 0, 'f', 1)
                                       .arg(rect.top(), 0, 'f', 1)
                                       .arg(rect.right(), 0, 'f', 1)
                                       .arg(rect.bottom(), 0, 'f', 1));
            }
            finishPickMode(this, viewer_, &picking_);
        });
    }

    reloadFields();
}

void FormDialog::reloadFields() {
    QApplication::setOverrideCursor(Qt::WaitCursor);
    auto fields = backend_->formFields(pw::fsPath(source_.toUtf8().toStdString()));
    QApplication::restoreOverrideCursor();
    if (!fields.ok()) {
        fillHint_->setText(TR("读取失败：%1").arg(QString::fromStdString(fields.status().toString())));
        return;
    }
    fields_ = fields.value();

    fillTable_->setRowCount(static_cast<int>(fields_.size()));
    extractTable_->setRowCount(static_cast<int>(fields_.size()));
    for (int i = 0; i < static_cast<int>(fields_.size()); ++i) {
        const pw::FormField& f = fields_[i];
        QString kind;
        switch (f.kind) {
            case pw::FieldKind::Text: kind = TR("文本"); break;
            case pw::FieldKind::Checkbox: kind = TR("勾选"); break;
            case pw::FieldKind::Choice: kind = TR("下拉"); break;
            case pw::FieldKind::Signature: kind = TR("签名"); break;
            default: kind = TR("未知"); break;
        }
        fillTable_->setItem(i, 0, new QTableWidgetItem(QString::fromStdString(f.name)));
        fillTable_->setItem(i, 1, new QTableWidgetItem(kind));
        fillTable_->setItem(i, 2, new QTableWidgetItem(QString::fromStdString(f.value)));
        fillTable_->setItem(i, 3, new QTableWidgetItem(QString::fromStdString(f.value)));

        extractTable_->setItem(i, 0, new QTableWidgetItem(QString::fromStdString(f.name)));
        extractTable_->setItem(i, 1, new QTableWidgetItem(kind));
        extractTable_->setItem(i, 2, new QTableWidgetItem(QString::fromStdString(f.value)));
        extractTable_->setItem(i, 3, new QTableWidgetItem(QString::number(f.page + 1)));
        extractTable_->setItem(i, 4, new QTableWidgetItem(
            QStringLiteral("%1,%2 → %3,%4")
                .arg(f.rect.x0, 0, 'f', 1).arg(f.rect.y0, 0, 'f', 1)
                .arg(f.rect.x1, 0, 'f', 1).arg(f.rect.y1, 0, 'f', 1)));
    }
    fillHint_->setText(fields_.empty()
                           ? TR("这份 PDF 没有表单字段。可以在「制作表单」里新建。")
                           : TR("共 %1 个字段。").arg(fields_.size()));
    emit logMessage(TR("读取到 %1 个表单字段").arg(fields_.size()));
}

void FormDialog::fillForm() {
    if (fields_.empty()) {
        QMessageBox::information(this, TR("没有字段"),
                                 TR("先点「读取表单字段」。"));
        return;
    }
    std::vector<pw::FieldValue> values;
    for (int i = 0; i < fillTable_->rowCount(); ++i) {
        auto* nameItem = fillTable_->item(i, 0);
        auto* valueItem = fillTable_->item(i, 3);
        if (nameItem == nullptr || valueItem == nullptr) continue;
        const QString target = valueItem->text();
        if (target.trimmed().isEmpty()) continue;
        pw::FieldValue fv;
        fv.name = nameItem->text().toStdString();
        fv.value = target.toStdString();
        values.push_back(fv);
    }
    if (values.empty()) {
        QMessageBox::information(this, TR("没有要填的值"),
                                 TR("在「要填成的值」列里写点什么。"));
        return;
    }
    const QString out = QFileDialog::getSaveFileName(this, TR("填写结果"),
                                                     suggestPdfOutput(source_, TR("_已填")),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const pw::Status st = backend_->fillForm(pw::fsPath(source_.toUtf8().toStdString()),
                                             pw::fsPath(out.toUtf8().toStdString()), values);
    QApplication::restoreOverrideCursor();
    if (!st.ok()) {
        QMessageBox::warning(this, TR("填写失败"), QString::fromStdString(st.toString()));
        return;
    }
    emit logMessage(TR("已填写 %1 个字段 -> %2").arg(values.size()).arg(out));
}

void FormDialog::addFieldSpec() {
    const QString name = fieldName_->text().trimmed();
    if (name.isEmpty()) {
        QMessageBox::information(this, TR("需要字段名"), TR("给字段起个名字。"));
        return;
    }
    pw::RectD rect =
        rectOf(fieldX0_->value(), fieldY0_->value(), fieldX1_->value(), fieldY1_->value());
    if (rect.empty()) {
        QMessageBox::information(this, TR("选区太小"), TR("先框选或手输一个矩形。"));
        return;
    }
    const QString kind = fieldKind_->currentData().toString();
    QString spec = QStringLiteral("%1:%2:%3:%4,%5,%6,%7")
                       .arg(name, kind)
                       .arg(fieldPage_->value())
                       .arg(rect.x0, 0, 'f', 1)
                       .arg(rect.y0, 0, 'f', 1)
                       .arg(rect.x1, 0, 'f', 1)
                       .arg(rect.y1, 0, 'f', 1);
    const QString options = fieldOptions_->text().trimmed();
    if (kind == QLatin1String("choice") && !options.isEmpty()) spec += QStringLiteral(":") + options;
    specList_->addItem(spec);
}

void FormDialog::removeFieldSpec() {
    const int row = specList_->currentRow();
    if (row >= 0) delete specList_->takeItem(row);
}

void FormDialog::createForm() {
    if (specList_->count() == 0) {
        QMessageBox::information(this, TR("还没有字段"),
                                 TR("先在上面添加至少一个字段。"));
        return;
    }
    const QString out = QFileDialog::getSaveFileName(this, TR("表单输出"),
                                                     suggestPdfOutput(source_, TR("_表单")),
                                                     QStringLiteral("PDF (*.pdf)"));
    if (out.isEmpty()) return;

    // 与 core 的 FieldSpec 对齐：按 "name:type:page:x0,y0,x1,y1[:opts]" 拆
    std::vector<pw::FieldSpec> specs;
    for (int i = 0; i < specList_->count(); ++i) {
        const QString text = specList_->item(i)->text();
        QStringList parts = text.split(QLatin1Char(':'));
        if (parts.size() < 4) continue;
        pw::FieldSpec spec;
        spec.name = parts[0].toStdString();
        const QString kind = parts[1];
        if (kind == QLatin1String("checkbox")) spec.kind = pw::FieldKind::Checkbox;
        else if (kind == QLatin1String("choice")) spec.kind = pw::FieldKind::Choice;
        else spec.kind = pw::FieldKind::Text;
        spec.page = parts[2].toInt() - 1;
        if (spec.page < 0) spec.page = 0;
        QStringList xy = parts[3].split(QLatin1Char(','));
        if (xy.size() == 4) {
            spec.rect.x0 = xy[0].toDouble();
            spec.rect.y0 = xy[1].toDouble();
            spec.rect.x1 = xy[2].toDouble();
            spec.rect.y1 = xy[3].toDouble();
        }
        if (parts.size() >= 5 && !parts[4].isEmpty()) {
            for (const QString& opt : parts[4].split(QLatin1Char('|')))
                if (!opt.isEmpty()) spec.options.push_back(opt.toStdString());
        }
        specs.push_back(spec);
    }
    if (specs.empty()) {
        QMessageBox::information(this, TR("没有有效字段"), TR("先添加字段。"));
        return;
    }

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const pw::Status st = backend_->createForm(pw::fsPath(source_.toUtf8().toStdString()),
                                               pw::fsPath(out.toUtf8().toStdString()), specs);
    QApplication::restoreOverrideCursor();
    if (!st.ok()) {
        QMessageBox::warning(this, TR("生成表单失败"),
                             QString::fromStdString(st.toString()));
        return;
    }
    emit logMessage(TR("已生成 %1 个可交互字段 -> %2").arg(specs.size()).arg(out));
}

void FormDialog::exportCsv() {
    if (fields_.empty()) {
        QMessageBox::information(this, TR("没有数据"),
                                 TR("先点「读取表单字段」。"));
        return;
    }
    const QString out = QFileDialog::getSaveFileName(
        this, TR("导出表单数据"),
        QFileInfo(source_).absolutePath() + QLatin1Char('/') +
            QFileInfo(source_).completeBaseName() + TR("_表单.csv"),
        QStringLiteral("CSV (*.csv)"));
    if (out.isEmpty()) return;

    // Excel 打开中文 CSV 需要 UTF-8 BOM
    QFile f(out);
    if (!f.open(QIODevice::WriteOnly)) {
        QMessageBox::warning(this, TR("写不了文件"), out);
        return;
    }
    QTextStream ts(&f);
    ts.setEncoding(QStringConverter::Utf8);
    ts << QChar(0xFEFF);
    ts << TR("字段,类型,值,页码,x0,y0,x1,y1\n");
    for (const pw::FormField& fld : fields_) {
        QString kind;
        switch (fld.kind) {
            case pw::FieldKind::Text: kind = TR("文本"); break;
            case pw::FieldKind::Checkbox: kind = TR("勾选"); break;
            case pw::FieldKind::Choice: kind = TR("下拉"); break;
            case pw::FieldKind::Signature: kind = TR("签名"); break;
            default: kind = TR("未知"); break;
        }
        ts << QString::fromStdString(fld.name) << ',' << kind << ','
           << QString::fromStdString(fld.value).replace(QLatin1Char(','), QLatin1Char(';')) << ','
           << (fld.page + 1) << ',' << fld.rect.x0 << ',' << fld.rect.y0 << ',' << fld.rect.x1 << ','
           << fld.rect.y1 << '\n';
    }
    f.close();
    emit logMessage(TR("已导出表单数据 -> %1").arg(out));
}
