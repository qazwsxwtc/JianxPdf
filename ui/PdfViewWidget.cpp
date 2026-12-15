#include "PdfViewWidget.h"
#include "I18nUi.h"

#include <QRubberBand>

#include <QAbstractSpinBox>
#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>

#include <QEvent>
#include <QFontMetrics>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPixmap>
#include <QPalette>
#include <QRect>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStyle>
#include <QTextEdit>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QtGlobal>
#include <algorithm>
#include <cmath>
#include <vector>
#include "jianxpdf/path_util.hpp"

namespace {
// 固定缩放档位：8% 到 800%，每次移动一档，比纯乘 1.25 更容易回到整值
const double kZoomSteps[] = {0.08, 0.1, 0.15, 0.25, 0.33, 0.5, 0.67, 0.75, 1.0,
                             1.25, 1.5, 1.75, 2.0, 2.5, 3.0, 4.0, 6.0, 8.0};
const int kZoomStepCount = static_cast<int>(sizeof(kZoomSteps) / sizeof(kZoomSteps[0]));

double nextZoomUp(double current) {
    for (int i = 0; i < kZoomStepCount; ++i) {
        if (kZoomSteps[i] > current + 1e-6) return kZoomSteps[i];
    }
    return kZoomSteps[kZoomStepCount - 1];
}

double nextZoomDown(double current) {
    for (int i = kZoomStepCount - 1; i >= 0; --i) {
        if (kZoomSteps[i] < current - 1e-6) return kZoomSteps[i];
    }
    return kZoomSteps[0];
}

// 导航条的高度：这条最后挂在主窗口状态栏里，和任务进度同一行
const int kNavBarHeight = 30;
// 连续滚动的版式参数：页间距、四周留白、预渲染范围（视口上下各多渲染这么多像素）
const int kPageGap = 14;
const int kPageMargin = 12;
const int kPrefetchPx = 400;
// 四页版式里"一组 2×2"和下一组之间的缝：比屏内的页间距宽一点，四页才看出是成组的
const int kQuadScreenGap = 30;

// 页面控件：QLabel 画的页面位图，这层再叠"选中的文字"。
// 位图必须留在 QLabel 自己手里（setPixmap 的原有逻辑一概不动），
// 选中层只是半透明的蓝块铺在上面，底下的字照样透得出来。
class PageItem : public QLabel {
public:
    using QLabel::QLabel;

    void setSelectionRects(const std::vector<QRect>& rects) {
        if (rects_ == rects) return;
        rects_ = rects;
        update();
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QLabel::paintEvent(event);
        if (rects_.empty()) return;
        QPainter painter(this);
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(45, 122, 235, 70));
        for (const QRect& rect : rects_) painter.drawRect(rect);
    }

private:
    std::vector<QRect> rects_;
};

// 一页里横向能分开的"栏"。双栏 / 三栏 PDF 的字符顺序是"整栏读完再下一栏"，
// 所以"鼠标在哪一栏"必须先定下来，否则行高一样的左右两栏会被算成同一行。
// 栏是按"行首落在哪儿"认的：同一栏的行左边缘对齐，换一栏整体右移一截；
// 这比"行的宽度"稳——双栏页里的 section 标题常横跨半个页宽，按宽度分会把两栏连成一片。
struct ColumnBand {
    double x0 = 0.0;  // 这一栏的行首 x
};

// 收集各行的行首 x（页顶上方那些 "Userid: CPM / Schema: …" 之类的隐藏行不算），
// 再把挨得近的行首并成一栏。20pt 内算同一个缩进，超过一行字宽才算另一栏。
void collectColumnBands(const std::vector<pw::TextChar>& chars, std::vector<ColumnBand>* out) {
    if (out == nullptr) return;
    out->clear();
    std::vector<double> heads;
    const int count = static_cast<int>(chars.size());
    int i = 0;
    while (i < count) {
        const int line = chars[i].line;
        int j = i;
        double x0 = chars[i].rect.x0;
        double x1 = chars[i].rect.x1;
        double y1 = chars[i].rect.y1;
        while (j < count && chars[j].line == line) {
            x0 = std::min(x0, chars[j].rect.x0);
            x1 = std::max(x1, chars[j].rect.x1);
            y1 = std::max(y1, chars[j].rect.y1);
            ++j;
        }
        if (y1 > 1.0 && x1 > x0) heads.push_back(x0);
        i = j;
    }
    if (heads.empty()) return;
    std::sort(heads.begin(), heads.end());
    // 聚成栏：同一个左边缘 ±20pt 的行算一栏；只有一两行的"栏"多是表格框/缩进，不算独立栏
    std::vector<ColumnBand> bands;
    std::vector<int> counts;
    for (double head : heads) {
        if (!bands.empty() && head - bands.back().x0 <= 20.0) {
            ++counts.back();
        } else {
            bands.push_back(ColumnBand{head});
            counts.push_back(1);
        }
    }
    for (std::size_t k = 0; k < bands.size(); ++k) {
        if (counts[k] >= 3 || bands.size() == 1) out->push_back(bands[k]);
    }
    if (out->empty()) out->push_back(bands.front());
}

// 某个横坐标落在哪一栏：取"行首在它左边（留 6pt 余量）的最后一栏"，
// 也就是它所在或紧挨着的那一栏；比所有栏都靠左时算第一栏。
int columnBandIndex(const std::vector<ColumnBand>& bands, double x) {
    int best = -1;
    for (std::size_t k = 0; k < bands.size(); ++k) {
        if (bands[k].x0 <= x + 6.0 && (best < 0 || bands[k].x0 > bands[best].x0)) {
            best = static_cast<int>(k);
        }
    }
    return best < 0 ? 0 : best;
}
}  // namespace

PdfViewWidget::PdfViewWidget(std::shared_ptr<pw::IPdfBackend> backend, QWidget* parent)
    : QWidget(parent), backend_(std::move(backend)) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);

    canvas_ = new QWidget(this);
    canvas_->setObjectName(QStringLiteral("pdfCanvas"));
    // 页与页之间的缝要能看出来，所以画布本身铺一层浅灰，页是白的
    canvas_->setStyleSheet(QStringLiteral("QWidget#pdfCanvas { background: #ececec; }"));
    canvas_->setAutoFillBackground(true);
    // 页的位置不交给布局管：单页/双页/四页是按"屏"算出来的坐标，由 applyZoomToPages
    // 直接 setGeometry（布局反而会把手工摆好的几何覆盖掉）

    scroll_ = new QScrollArea(this);
    scroll_->setObjectName(QStringLiteral("pdfScroll"));
    scroll_->setWidget(canvas_);
    // 画布尺寸由页叠决定；视口小于它就出现滚动条（AsNeeded）
    scroll_->setWidgetResizable(false);
    scroll_->setAlignment(Qt::AlignHCenter);
    scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll_->setBackgroundRole(QPalette::Midlight);
    // 滚轮事件先到 viewport，Ctrl + 滚轮要在这里拦下来做缩放
    scroll_->viewport()->installEventFilter(this);
    // 滚动 → 补渲染视口附近的页 + 更新"当前第几页"
    connect(scroll_->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] {
        updateVisiblePages();
        syncCurrentPage();
    });
    // 窗口变大/换文档后可滚范围变了，同样要补渲染
    connect(scroll_->verticalScrollBar(), &QScrollBar::rangeChanged, this,
            [this] { updateVisiblePages(); });
    // 滚轮一格走 3 行；单步给大一点，长文档才不用滚半天
    scroll_->verticalScrollBar()->setSingleStep(48);
    // 预览占满剩余空间；底部导航条挂在状态栏上，不在这里
    layout->addWidget(scroll_, 1);

    hint_ = new QLabel(this);
    hint_->setAlignment(Qt::AlignCenter);
    hint_->setWordWrap(true);
    hint_->setStyleSheet("color:#666; padding:32px;");
    layout->addWidget(hint_);

    createNavBar();

    showHint(backend_ && backend_->available()
                 ? TR("打开一个 PDF 开始预览")
                 : TR("PDF 后端不可用：%1\n\n构建时启用 -DJIANXPDF_WITH_MUPDF=ON 并指定 MuPDF SDK 路径。")
                       .arg(backend_ ? QString::fromStdString(backend_->unavailableReason())
                                     : TR("backend 为空")));

    // 键盘也能翻页：PageUp / PageDown 跟上一页 / 下一页对应
    auto* prevShortcut = new QShortcut(QKeySequence(Qt::Key_PageUp), this);
    connect(prevShortcut, &QShortcut::activated, this, [this] { showPage(currentPage_ - 1); });
    auto* nextShortcut = new QShortcut(QKeySequence(Qt::Key_PageDown), this);
    connect(nextShortcut, &QShortcut::activated, this, [this] { showPage(currentPage_ + 1); });

    // Ctrl+C：把选中的文字放进剪贴板。焦点在输入框 / 页码框里时不抢，
    // 让那些控件走自己的复制逻辑（不然在页码框里按 Ctrl+C 会复制成预览里的字）。
    auto* copyShortcut = new QShortcut(QKeySequence::Copy, this);
    copyShortcut->setContext(Qt::WindowShortcut);
    connect(copyShortcut, &QShortcut::activated, this, [this] {
        QWidget* focus = QApplication::focusWidget();
        if (qobject_cast<QLineEdit*>(focus) != nullptr ||
            qobject_cast<QAbstractSpinBox*>(focus) != nullptr ||
            qobject_cast<QTextEdit*>(focus) != nullptr ||
            qobject_cast<QPlainTextEdit*>(focus) != nullptr) {
            return;
        }
        copySelection();
    });
    // Esc 清掉选中：和大多数阅读器一致，不用去点空白处
    auto* escShortcut = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    escShortcut->setContext(Qt::WindowShortcut);
    connect(escShortcut, &QShortcut::activated, this, [this] {
        if (hasSelection()) clearSelection();
    });
}

void PdfViewWidget::createNavBar() {
    // 导航控件条：不占预览区的位置，交给主窗口挂到状态栏上（和任务进度同一行）。
    // 左边排 上一页/下一页/放大/缩小/[页码]/总页数/百分比，最右边一个折叠按钮。
    navBar_ = new QWidget(this);
    navBar_->setObjectName(QStringLiteral("pageNav"));
    // 挂在状态栏上，背景透明；按钮给深一点的字色，免得在状态栏灰底上像"禁用"
    navBar_->setStyleSheet(QStringLiteral(
        "#pageNav { background: transparent; }"
        "#pageNav QToolButton { color: #202020; padding: 2px 6px; border-radius: 3px; }"
        "#pageNav QToolButton:hover { background: #e4e4e4; }"
        "#pageNav QToolButton:disabled { color: #a0a0a0; }"));
    navBar_->setFixedHeight(kNavBarHeight);
    // 宽度只要装得下这一排按钮就行：状态栏把剩下的空间留给左侧状态文字，
    // 别让导航条自己撑满整行（撑满了中间就是一大片空白）
    navBar_->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    navBar_->hide();

    auto* navLayout = new QHBoxLayout(navBar_);
    navLayout->setContentsMargins(2, 0, 6, 0);
    navLayout->setSpacing(6);
    // 空白全部留在最左边：控件和「收起」紧挨着排成一组，整组贴窗口右侧。
    // 原来是"控件靠左 + stretch + 收起钉最右"，窗口一宽，150% 和 收起 之间就空出一条灰带。
    navLayout->addStretch(1);

    auto addButton = [this, navLayout](const QString& text, const QString& tip) {
        auto* button = new QToolButton(navBar_);
        button->setText(text);
        button->setToolTip(tip);
        button->setAutoRaise(true);
        button->setCursor(Qt::PointingHandCursor);
        navLayout->addWidget(button);
        return button;
    };
    auto addSeparator = [this, navLayout]() {
        auto* line = new QFrame(navLayout->parentWidget());
        line->setFrameShape(QFrame::VLine);
        line->setFrameShadow(QFrame::Sunken);
        navLayout->addWidget(line);
        navSeparators_.push_back(line);
    };

    prevBtn_ = addButton(TR("上一页"), TR("上一页（PageUp）"));
    nextBtn_ = addButton(TR("下一页"), TR("下一页（PageDown）"));
    prevBtn_->setObjectName(QStringLiteral("prevPageButton"));
    nextBtn_->setObjectName(QStringLiteral("nextPageButton"));
    connect(prevBtn_, &QToolButton::clicked, this, [this] { showPage(currentPage_ - 1); });
    connect(nextBtn_, &QToolButton::clicked, this, [this] { showPage(currentPage_ + 1); });

    addSeparator();
    zoomInBtn_ = addButton(TR("放大"), TR("放大一档（Ctrl + 滚轮向上）"));
    zoomOutBtn_ = addButton(TR("缩小"), TR("缩小一档（Ctrl + 滚轮向下）"));
    zoomInBtn_->setObjectName(QStringLiteral("zoomInButton"));
    zoomOutBtn_->setObjectName(QStringLiteral("zoomOutButton"));
    connect(zoomInBtn_, &QToolButton::clicked, this, [this] { zoomIn(); });
    connect(zoomOutBtn_, &QToolButton::clicked, this, [this] { zoomOut(); });

    addSeparator();
    pageSpin_ = new QSpinBox(navBar_);
    pageSpin_->setObjectName(QStringLiteral("pageSpin"));
    pageSpin_->setRange(1, 1);
    pageSpin_->setAlignment(Qt::AlignRight);
    pageSpin_->setKeyboardTracking(false);  // 输入完回车/失焦才跳，不要边打字边跳
    pageSpin_->setFixedWidth(56);
    pageSpin_->setToolTip(TR("输入页码后回车，直接跳到那一页"));
    navLayout->addWidget(pageSpin_);
    connect(pageSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int page) {
        if (document_ && page != currentPage_) showPage(page);
    });

    pageTotal_ = new QLabel(QStringLiteral(" / 0"), navBar_);
    navLayout->addWidget(pageTotal_);

    zoomText_ = new QLabel(QStringLiteral("150%"), navBar_);
    zoomText_->setMinimumWidth(40);
    zoomText_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    zoomText_->setStyleSheet("color:#555;");
    navLayout->addWidget(zoomText_);

    // 版式切换：按钮上写着当前版式（单页/双页/四页），点开三选一
    addSeparator();
    layoutBtn_ = new QToolButton(navBar_);
    layoutBtn_->setObjectName(QStringLiteral("layoutModeButton"));
    layoutBtn_->setPopupMode(QToolButton::InstantPopup);
    layoutBtn_->setAutoRaise(true);
    layoutBtn_->setCursor(Qt::PointingHandCursor);
    layoutBtn_->setToolTip(TR("页面版式：一屏显示 1 页、2 页（并排）或 4 页（2×2）"));
    auto* layoutMenu = new QMenu(layoutBtn_);
    layoutActs_.resize(3);
    const struct {
        PdfViewWidget::LayoutMode mode;
        const char* name;
        const char* objectName;
        const char* tip;
    } kLayoutItems[] = {
        {PdfViewWidget::LayoutMode::Single, "单页", "navLayoutSingleAction",
         "一屏 1 页，竖着往下滚（连续滚动）"},
        {PdfViewWidget::LayoutMode::Duo, "双页", "navLayoutDuoAction", "一屏 2 页并排，跨页对照"},
        {PdfViewWidget::LayoutMode::Quad, "四页", "navLayoutQuadAction", "一屏 4 页，2×2 摆开"},
    };
    auto* layoutGroup = new QActionGroup(layoutMenu);
    layoutGroup->setExclusive(true);
    for (int i = 0; i < 3; ++i) {
        QAction* act = layoutMenu->addAction(TR(kLayoutItems[i].name));
        act->setObjectName(QString::fromLatin1(kLayoutItems[i].objectName));
        act->setToolTip(TR(kLayoutItems[i].tip));
        act->setCheckable(true);
        act->setActionGroup(layoutGroup);
        const PdfViewWidget::LayoutMode mode = kLayoutItems[i].mode;
        connect(act, &QAction::triggered, this, [this, mode] { setLayoutMode(mode); });
        layoutActs_[i] = act;
    }
    layoutBtn_->setMenu(layoutMenu);
    navLayout->addWidget(layoutBtn_);
    updateLayoutButton();

    // 折叠按钮跟在这一组末尾，中间不再插空白：一眼能看出它就是这排控件的收尾
    addSeparator();
    foldBtn_ = new QToolButton(navBar_);
    foldBtn_->setObjectName(QStringLiteral("navFoldButton"));
    foldBtn_->setText(TR("收起 ▸"));
    foldBtn_->setToolTip(TR("向右收起导航条（上一页/下一页/缩放/页码）"));
    foldBtn_->setAutoRaise(true);
    foldBtn_->setCursor(Qt::PointingHandCursor);
    navLayout->addWidget(foldBtn_);
    connect(foldBtn_, &QToolButton::clicked, this, [this] { setNavCollapsed(!navCollapsed_); });
}

bool PdfViewWidget::isNavCollapsed() const { return navCollapsed_; }

void PdfViewWidget::setNavCollapsed(bool collapsed) {
    navCollapsed_ = collapsed;
    QWidget* const controls[] = {prevBtn_, nextBtn_, zoomInBtn_, zoomOutBtn_, pageSpin_, pageTotal_,
                                 zoomText_, layoutBtn_};
    for (QWidget* control : controls) {
        if (control != nullptr) control->setVisible(!collapsed);
    }
    // 竖线跟着藏：收起后只剩「展开」这一个按钮，别留几根孤零零的线
    for (QWidget* line : navSeparators_) {
        if (line != nullptr) line->setVisible(!collapsed);
    }
    if (foldBtn_ != nullptr) {
        foldBtn_->setText(collapsed ? TR("◂ 展开") : TR("收起 ▸"));
        foldBtn_->setToolTip(collapsed
                                 ? TR("展开导航条（上一页/下一页/缩放/页码）")
                                 : TR("向右收起导航条（上一页/下一页/缩放/页码）"));
    }
    // 高度保持不动：这条挂在状态栏上，一收一放改高度会让最底下那行来回跳
}

void PdfViewWidget::updateNavBar() {
    if (pageSpin_ == nullptr) return;
    const bool hasDoc = document_ != nullptr;
    {
        QSignalBlocker blocker(pageSpin_);
        pageSpin_->setRange(1, qMax(1, pageCount_));
        pageSpin_->setValue(qMax(1, currentPage_));
    }
    pageSpin_->setEnabled(hasDoc);
    pageTotal_->setText(QStringLiteral(" / %1").arg(pageCount_));
    zoomText_->setText(QStringLiteral("%1%").arg(zoomPercent()));
    prevBtn_->setEnabled(hasDoc && currentPage_ > 1);
    nextBtn_->setEnabled(hasDoc && currentPage_ < pageCount_);
    // 有文档时缩放按钮始终可用（已经在最大/最小档位时也允许点，点完就停在那儿）
    zoomInBtn_->setEnabled(hasDoc && zoom_ < 8.0 - 1e-6);
    zoomOutBtn_->setEnabled(hasDoc && zoom_ > 0.08 + 1e-6);
    updateLayoutButton();
    navBar_->setVisible(hasDoc);
}

bool PdfViewWidget::eventFilter(QObject* watched, QEvent* event) {
    if (watched == (scroll_ != nullptr ? scroll_->viewport() : nullptr) &&
        event->type() == QEvent::Wheel) {
        auto* wheel = static_cast<QWheelEvent*>(event);
        if ((wheel->modifiers() & Qt::ControlModifier) != 0 && document_) {
            // 上滚放大、下滚缩小；锚点用鼠标所在位置，缩放后指针下的内容不动
            const int dy = wheel->angleDelta().y();
            if (dy != 0) {
                const double target = dy > 0 ? nextZoomUp(zoom_) : nextZoomDown(zoom_);
                zoomAt(target, wheel->position().toPoint());
            }
            return true;
        }
    }

    // 页面上右键：把"第几页 + 屏幕坐标"发给主窗口，就地弹出编辑菜单
    // （不按 selectMode 拦，随时可以右键改东西）
    if (auto* label = qobject_cast<QLabel*>(watched)) {
        if (event->type() == QEvent::ContextMenu) {
            int index = -1;
            for (std::size_t i = 0; i < pageLabels_.size(); ++i) {
                if (pageLabels_[i] == label) {
                    index = static_cast<int>(i);
                    break;
                }
            }
            if (index >= 0) {
                auto* ce = static_cast<QContextMenuEvent*>(event);
                emit contextMenuRequested(index + 1, ce->globalPos());
                return true;
            }
        }
    }

    // 框选：拖动画一个矩形，松手把"页号 + 显示空间 pt 矩形"发出去
    if (selectMode_) {
        if (auto* label = qobject_cast<QLabel*>(watched)) {
            if (handleSelectEvent(label, event)) return true;
        }
    }
    // 手绘：按住拖动记点，松手把折线发出去
    if (inkMode_) {
        if (auto* label = qobject_cast<QLabel*>(watched)) {
            if (handleInkEvent(label, event)) return true;
        }
    }
    // 普通模式：按住左键拖动选字（框选 / 手绘是显式开关，优先于选字）
    if (!selectMode_ && !inkMode_) {
        if (auto* label = qobject_cast<QLabel*>(watched)) {
            if (handleTextEvent(label, event)) return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void PdfViewWidget::setInkMode(bool on) {
    inkMode_ = on;
    if (on) {
        selectMode_ = false;
        dragging_ = false;
        if (rubber_ != nullptr) rubber_->hide();
        clearSelection();  // 进手绘模式就别让上一段选中的蓝块还留着
    }
    inkDrawing_ = false;
    inkPoints_.clear();
    for (QLabel* lb : pageLabels_) {
        if (lb != nullptr) lb->setCursor(on ? Qt::CrossCursor : Qt::ArrowCursor);
    }
}

bool PdfViewWidget::handleInkEvent(QLabel* label, QEvent* event) {
    int index = -1;
    for (std::size_t i = 0; i < pageLabels_.size(); ++i) {
        if (pageLabels_[i] == label) {
            index = static_cast<int>(i);
            break;
        }
    }
    if (index < 0) return false;
    const double z = zoom_ > 1e-6 ? zoom_ : 1.0;

    switch (event->type()) {
        case QEvent::MouseButtonPress: {
            auto* me = static_cast<QMouseEvent*>(event);
            if (me->button() != Qt::LeftButton) return false;
            inkDrawing_ = true;
            inkPage_ = index + 1;
            inkPoints_.clear();
            inkPoints_.append(QPointF(me->position().x() / z, me->position().y() / z));
            return true;
        }
        case QEvent::MouseMove: {
            if (!inkDrawing_) return false;
            auto* me = static_cast<QMouseEvent*>(event);
            QPointF p(me->position().x() / z, me->position().y() / z);
            // 太密的点没必要留，1.2pt 一个足够顺
            if (!inkPoints_.isEmpty()) {
                const QPointF d = p - inkPoints_.last();
                if (std::abs(d.x()) + std::abs(d.y()) < 1.2) return true;
            }
            inkPoints_.append(p);
            return true;
        }
        case QEvent::MouseButtonRelease: {
            if (!inkDrawing_) return false;
            inkDrawing_ = false;
            auto* me = static_cast<QMouseEvent*>(event);
            QPointF p(me->position().x() / z, me->position().y() / z);
            if (inkPoints_.isEmpty() ||
                std::abs((p - inkPoints_.last()).x()) + std::abs((p - inkPoints_.last()).y()) >= 1.2) {
                inkPoints_.append(p);
            }
            if (inkPoints_.size() < 2) return true;
            emit inkDrawn(inkPage_, inkPoints_);
            inkMode_ = false;
            for (QLabel* lb : pageLabels_) {
                if (lb != nullptr) lb->setCursor(Qt::ArrowCursor);
            }
            return true;
        }
        default:
            break;
    }
    return false;
}

void PdfViewWidget::setSelectMode(bool on) {
    selectMode_ = on;
    for (QLabel* lb : pageLabels_) {
        if (lb != nullptr) lb->setCursor(on ? Qt::CrossCursor : Qt::ArrowCursor);
    }
    if (!on && rubber_ != nullptr) rubber_->hide();
    // 进框选模式先清掉文字选中：两种"拖"同时在页面上会让人分不清拖出来的是框还是字
    if (on) clearSelection();
    dragging_ = false;
}

bool PdfViewWidget::handleSelectEvent(QLabel* label, QEvent* event) {
    int index = -1;
    for (std::size_t i = 0; i < pageLabels_.size(); ++i) {
        if (pageLabels_[i] == label) {
            index = static_cast<int>(i);
            break;
        }
    }
    if (index < 0) return false;

    switch (event->type()) {
        case QEvent::MouseButtonPress: {
            auto* me = static_cast<QMouseEvent*>(event);
            if (me->button() != Qt::LeftButton) return false;
            dragging_ = true;
            dragOrigin_ = me->position().toPoint();
            // 换了一页（或文档刚重载过）就重建：橡皮筋的父是页 label，
            // 挂在别的页上会把虚线框画到错误的页面上
            if (rubber_ != nullptr && rubber_->parentWidget() != label) {
                rubber_->deleteLater();
                rubber_.clear();
            }
            if (rubber_ == nullptr) {
                rubber_ = new QRubberBand(QRubberBand::Rectangle, label);
                rubber_->setStyleSheet(QStringLiteral("QRubberBand { border: 1px dashed #c0392b;"
                                                      " background: rgba(192,57,43,0.15); }"));
            }
            rubber_->setGeometry(QRect(dragOrigin_, QSize(1, 1)));
            rubber_->show();
            return true;
        }
        case QEvent::MouseMove: {
            if (!dragging_ || rubber_ == nullptr) return false;
            auto* me = static_cast<QMouseEvent*>(event);
            const QRect area = label->rect();
            QPoint p = me->position().toPoint();
            p.setX(qBound(area.left(), p.x(), area.right()));
            p.setY(qBound(area.top(), p.y(), area.bottom()));
            rubber_->setGeometry(QRect(dragOrigin_, p).normalized());
            return true;
        }
        case QEvent::MouseButtonRelease: {
            if (!dragging_) return false;
            dragging_ = false;
            auto* me = static_cast<QMouseEvent*>(event);
            const QRect px = rubber_ != nullptr ? rubber_->geometry()
                                                : QRect(dragOrigin_, me->position().toPoint());
            const double z = zoom_ > 1e-6 ? zoom_ : 1.0;
            QRectF pt(px.x() / z, px.y() / z, px.width() / z, px.height() / z);
            if (pt.width() < 3.0 || pt.height() < 3.0) {
                // 点一下不算框选，避免误触
                if (rubber_ != nullptr) rubber_->hide();
                return true;
            }
            selPage_ = index + 1;
            selRect_ = pt;
            emit rectSelected(selPage_, selRect_);
            return true;
        }
        default:
            break;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 文字选中 / 复制
//
// 页面控件上显示的是位图，没有可选的文字对象，所以选中靠"逐字版面"自己算：
// 后端给每个字的矩形（显示空间 pt），这里做两件事——把鼠标位置换算成插入位、
// 把选中区间画成半透明蓝块。坐标一律 pt，缩放时只需重画，不用重新命中。
// ---------------------------------------------------------------------------

const std::vector<pw::TextChar>* PdfViewWidget::pageChars(int index) const {
    if (!document_ || index < 0 || index >= pageCount_) return nullptr;
    if (static_cast<int>(pageText_.size()) != pageCount_) pageText_.resize(pageCount_);
    PageText& slot = pageText_[index];
    if (!slot.loaded) {
        // 读失败也标成已读：扫描件每页都会失败，不标的话每次移动都要再解析一遍
        slot.loaded = true;
        std::vector<pw::TextChar> chars;
        if (document_->pageTextLayout(index, &chars).ok()) slot.chars = std::move(chars);
    }
    return &slot.chars;
}

void PdfViewWidget::pageScale(int page, double* sx, double* sy, QPointF* offset) const {
    const double fallback = zoom_ > 1e-6 ? zoom_ : 1.0;
    *sx = fallback;
    *sy = fallback;
    offset->setX(0.0);
    offset->setY(0.0);
    QLabel* label = pageLabelAt(page + 1);
    if (label == nullptr) return;
    // renderPage 对超大页会降采样：这时 label 里的位图比"pt × zoom"小，并且居中留白，
    // 选中块必须按位图实际尺寸和位置换算，否则高倍放大后高亮会从文字上飘出去
    const QPixmap pm = label->pixmap(Qt::ReturnByValue);
    if (pm.isNull()) return;
    const double wpt = (page >= 0 && page < static_cast<int>(pageWpt_.size())) ? pageWpt_[page] : 0.0;
    const double hpt = (page >= 0 && page < static_cast<int>(pageHpt_.size())) ? pageHpt_[page] : 0.0;
    if (wpt <= 0.0 || hpt <= 0.0) return;
    *sx = static_cast<double>(pm.width()) / wpt;
    *sy = static_cast<double>(pm.height()) / hpt;
    offset->setX((label->width() - pm.width()) / 2.0);
    offset->setY((label->height() - pm.height()) / 2.0);
}

QRect PdfViewWidget::labelRectOfPt(int page, const pw::RectD& rect) const {
    double sx = 1.0;
    double sy = 1.0;
    QPointF offset;
    pageScale(page, &sx, &sy, &offset);
    const QRectF px(offset.x() + rect.x0 * sx, offset.y() + rect.y0 * sy, (rect.x1 - rect.x0) * sx,
                    (rect.y1 - rect.y0) * sy);
    return px.toAlignedRect();
}

QPointF PdfViewWidget::pagePtOfLabel(int page, const QPointF& pos) const {
    double sx = 1.0;
    double sy = 1.0;
    QPointF offset;
    pageScale(page, &sx, &sy, &offset);
    if (sx < 1e-9) sx = 1.0;
    if (sy < 1e-9) sy = 1.0;
    return QPointF((pos.x() - offset.x()) / sx, (pos.y() - offset.y()) / sy);
}

int PdfViewWidget::charIndexAt(const std::vector<pw::TextChar>& chars, const QPointF& pt,
                               int hintIndex) const {
    if (chars.empty()) return 0;
    const int count = static_cast<int>(chars.size());
    std::vector<ColumnBand> bands;
    collectColumnBands(chars, &bands);
    // 先定"在哪一栏找"：拖动的锚点在哪一栏、鼠标也还在这一栏里，就锁在这一栏；
    // 刚按下（没有锚点）时锁在鼠标所在的那一栏。双栏页两栏之间只有十几 pt 的缝，
    // 只按纵向找"最近的行"会跳到另一栏，而选区是字符下标区间，跨栏就会整栏一起圈进来。
    int locked = -1;
    if (hintIndex >= 0 && hintIndex < count) {
        const int hintBand = columnBandIndex(bands, chars[hintIndex].rect.x0);
        const int pointBand = columnBandIndex(bands, pt.x());
        if (hintBand == pointBand) locked = hintBand;
    } else {
        locked = columnBandIndex(bands, pt.x());
    }

    // 行优先：纵向落在同一条"行带"里（差半个字高以内算同一档）再比横向距离，
    // 横向打平就偏向更靠右的那一栏——这样点在栏间空隙里也能落到更近的那一栏。
    int bestBegin = -1;
    int bestEnd = -1;
    double bestBucket = 0.0;
    double bestDx = 0.0;
    double bestX0 = 0.0;
    int i = 0;
    while (i < count) {
        const int line = chars[i].line;
        int j = i;
        double y0 = chars[i].rect.y0;
        double y1 = chars[i].rect.y1;
        double x0 = chars[i].rect.x0;
        double x1 = chars[i].rect.x1;
        while (j < count && chars[j].line == line) {
            y0 = std::min(y0, chars[j].rect.y0);
            y1 = std::max(y1, chars[j].rect.y1);
            x0 = std::min(x0, chars[j].rect.x0);
            x1 = std::max(x1, chars[j].rect.x1);
            ++j;
        }
        const bool inBand = locked < 0 || columnBandIndex(bands, x0) == locked;
        if (inBand) {
            const double dy = pt.y() < y0 ? (y0 - pt.y()) : (pt.y() > y1 ? (pt.y() - y1) : 0.0);
            const double dx = pt.x() < x0 ? (x0 - pt.x()) : (pt.x() > x1 ? (pt.x() - x1) : 0.0);
            const double lineH = std::max(1.0, y1 - y0);
            const double bucket = std::floor(dy / (0.8 * lineH));
            const bool better =
                bestBegin < 0 || bucket < bestBucket - 1e-9 ||
                (bucket <= bestBucket + 1e-9 &&
                 (dx < bestDx - 1e-6 || (qAbs(dx - bestDx) <= 1e-6 && x0 > bestX0)));
            if (better) {
                bestBucket = bucket;
                bestDx = dx;
                bestX0 = x0;
                bestBegin = i;
                bestEnd = j;
            }
        }
        i = j;
    }
    if (bestBegin < 0) {
        bestBegin = 0;
        bestEnd = count;
    }
    // 行内：第一个"中心在鼠标右边"的字就是插入位；都不到就是行尾
    for (int k = bestBegin; k < bestEnd; ++k) {
        if (pt.x() < (chars[k].rect.x0 + chars[k].rect.x1) * 0.5) return k;
    }
    return bestEnd;
}

bool PdfViewWidget::hitTestText(const std::vector<pw::TextChar>& chars, const QPointF& pt) const {
    for (const pw::TextChar& c : chars) {
        // 上下放宽三成字高、左右放宽一个多 pt：光标不要在字缝里来回跳成箭头
        const double padY = (c.rect.y1 - c.rect.y0) * 0.35;
        if (pt.y() >= c.rect.y0 - padY && pt.y() <= c.rect.y1 + padY && pt.x() >= c.rect.x0 - 1.5 &&
            pt.x() <= c.rect.x1 + 1.5) {
            return true;
        }
    }
    return false;
}

PdfViewWidget::CaretPos PdfViewWidget::caretAt(const QPoint& globalPos) const {
    CaretPos pos;
    if (canvas_ == nullptr || pageLabels_.empty()) return pos;

    // 落在哪一页由版式几何直接算（单页/双页/四页同一套；缝里归"还没越过它的那一页"）
    const QPoint inCanvas = canvas_->mapFromGlobal(globalPos);
    int target = pageIndexAtCanvasPos(inCanvas);
    if (target < 0) target = static_cast<int>(pageLabels_.size()) - 1;

    const std::vector<pw::TextChar>* chars = pageChars(target);
    pos.page = target;
    if (chars == nullptr || chars->empty()) {
        pos.index = 0;
        return pos;
    }
    QLabel* label = pageLabels_[static_cast<std::size_t>(target)];
    // 直接用控件自己的坐标映射：页在画布上居中，横向偏移不必自己算
    const QPointF local(label->mapFromGlobal(globalPos));
    // 拖动中：把锚点带进去，鼠标还在同一栏里就只在这一栏里找插入位（双栏页不串栏）
    const int hint = (textDrag_ && selAnchor_.page == target) ? selAnchor_.index : -1;
    pos.index = charIndexAt(*chars, pagePtOfLabel(target, local), hint);
    return pos;
}

void PdfViewWidget::orderedSelection(CaretPos* from, CaretPos* to) const {
    CaretPos a = selAnchor_;
    CaretPos b = selFocus_;
    if (b.page < a.page || (b.page == a.page && b.index < a.index)) std::swap(a, b);
    *from = a;
    *to = b;
}

bool PdfViewWidget::hasTextRange() const {
    CaretPos from;
    CaretPos to;
    orderedSelection(&from, &to);
    if (from.page < 0) return false;
    return from.page != to.page || to.index > from.index;
}

bool PdfViewWidget::hasSelection() const { return selActive_ && hasTextRange(); }

QString PdfViewWidget::selectedText() const {
    if (!selActive_) return QString();
    CaretPos from;
    CaretPos to;
    orderedSelection(&from, &to);
    if (from.page < 0) return QString();

    QString out;
    int prevPage = -1;
    int prevLine = -1;
    double prevX1 = 0.0;
    double prevSize = 0.0;
    for (int page = from.page; page <= to.page; ++page) {
        const std::vector<pw::TextChar>* chars = pageChars(page);
        if (chars == nullptr || chars->empty()) continue;
        const int count = static_cast<int>(chars->size());
        const int lo = (page == from.page) ? qBound(0, from.index, count) : 0;
        const int hi = (page == to.page) ? qBound(0, to.index, count) : count;
        for (int k = lo; k < hi; ++k) {
            const pw::TextChar& c = (*chars)[k];
            if (!out.isEmpty()) {
                if (page != prevPage || c.line != prevLine) {
                    out += QLatin1Char('\n');  // 换行 / 换页都落成 \n
                } else {
                    // 很多 PDF 是逐词定位、根本没写空格字形：两个词之间空出接近一个字宽，
                    // 就补一个空格，否则复制出来会是 "HelloWorld"
                    if (c.rect.x0 - prevX1 > qMax(0.3 * prevSize, 0.6)) out += QLatin1Char(' ');
                }
            }
            out += QString::fromStdString(c.text);
            prevPage = page;
            prevLine = c.line;
            prevX1 = c.rect.x1;
            prevSize = c.size;
        }
    }
    return out;
}

int PdfViewWidget::copySelection() {
    const QString text = selectedText();
    if (text.isEmpty()) return 0;
    QGuiApplication::clipboard()->setText(text);
    emit selectionCopied(text);
    return static_cast<int>(text.size());
}

QRect PdfViewWidget::firstCharRect(int page1) const {
    const int page = page1 - 1;
    const std::vector<pw::TextChar>* chars = pageChars(page);
    if (chars == nullptr || chars->empty()) return QRect();
    return labelRectOfPt(page, chars->front().rect);
}

QVector<PdfViewWidget::SelectionBlock> PdfViewWidget::selectionBlocks() const {
    QVector<SelectionBlock> blocks;
    if (!selActive_ || !hasTextRange()) return blocks;
    CaretPos from;
    CaretPos to;
    orderedSelection(&from, &to);
    if (from.page < 0) return blocks;

    for (int page = from.page; page <= to.page; ++page) {
        const std::vector<pw::TextChar>* chars = pageChars(page);
        if (chars == nullptr || chars->empty()) continue;
        const int count = static_cast<int>(chars->size());
        const int lo = (page == from.page) ? qBound(0, from.index, count) : 0;
        const int hi = (page == to.page) ? qBound(0, to.index, count) : count;

        int line = -1;
        bool open = false;
        QRectF acc;
        QString accText;
        double accSize = 0;
        for (int k = lo; k < hi; ++k) {
            const pw::TextChar& c = (*chars)[k];
            const QRectF r(c.rect.x0, c.rect.y0, c.rect.x1 - c.rect.x0, c.rect.y1 - c.rect.y0);
            if (r.width() <= 0.0 || r.height() <= 0.0) continue;
            const bool blank = QString::fromStdString(c.text).trimmed().isEmpty();
            if (open && line == c.line) {
                // 同一行：接着并（行尾的空格也就不单独成块）。逐词定位的 PDF 没写空格字形，
                // 空出接近半个字宽时补一个空格，重写这一行时才不会粘成一串
                if (!blank && !accText.isEmpty() &&
                    r.left() - acc.right() > qMax(0.3 * c.size, 0.6)) {
                    accText += QLatin1Char(' ');
                }
                acc = acc.united(r);
                accText += QString::fromStdString(c.text);
                accSize = qMax(accSize, c.size);
                continue;
            }
            // 换行了（或这一行还没开始）：先把上一行封块
            if (open) blocks.push_back(SelectionBlock{page + 1, acc, accText, accSize});
            open = false;
            accText.clear();
            accSize = 0;
            line = c.line;
            // 行首多拖出来的空格/制表：跳过，不然高亮会从行首空出一段
            if (blank) continue;
            acc = r;
            accText = QString::fromStdString(c.text);
            accSize = c.size;
            open = true;
        }
        if (open) blocks.push_back(SelectionBlock{page + 1, acc, accText, accSize});
    }
    return blocks;
}

void PdfViewWidget::selectRect(int page, const QRectF& rect) {
    const int index = page - 1;
    if (index < 0 || index >= static_cast<int>(pageLabels_.size())) return;
    const std::vector<pw::TextChar>* chars = pageChars(index);
    if (chars == nullptr || chars->empty()) return;
    selAnchor_.page = index;
    selAnchor_.index = charIndexAt(*chars, rect.topLeft());
    selFocus_.page = index;
    selFocus_.index = charIndexAt(*chars, rect.bottomRight());
    selActive_ = hasTextRange();
    textDrag_ = false;
    updateSelectionOverlays();
}

// 页面重载 / 换文档时也会走这里：状态和蓝块一起清干净
void PdfViewWidget::clearSelection() {
    selActive_ = false;
    textDrag_ = false;
    selAnchor_ = CaretPos();
    selFocus_ = CaretPos();
    updateSelectionOverlays();
}

void PdfViewWidget::updateSelectionOverlays() {
    CaretPos from;
    CaretPos to;
    from.page = -1;
    if (selActive_ && hasTextRange()) orderedSelection(&from, &to);

    for (int page = 0; page < static_cast<int>(pageLabels_.size()); ++page) {
        auto* item = static_cast<PageItem*>(pageLabels_[page]);
        std::vector<QRect> rects;
        // 没渲染出来的页（位图被释放）不画选中块：画在空白页上只会让人以为选错了地方
        if (from.page >= 0 && page >= from.page && page <= to.page &&
            !pageLabels_[page]->pixmap(Qt::ReturnByValue).isNull()) {
            const std::vector<pw::TextChar>* chars = pageChars(page);
            if (chars != nullptr && !chars->empty()) {
                const int count = static_cast<int>(chars->size());
                const int lo = (page == from.page) ? qBound(0, from.index, count) : 0;
                const int hi = (page == to.page) ? qBound(0, to.index, count) : count;
                int lastLine = -1;
                QRect acc;
                for (int k = lo; k < hi; ++k) {
                    const pw::TextChar& c = (*chars)[k];
                    QRect px = labelRectOfPt(page, c.rect);
                    if (px.width() < 1) px.setWidth(1);
                    if (px.height() < 1) px.setHeight(1);
                    // 同一行上相邻的字拼成一条，别画成一排小方块（字之间本来就紧挨着）
                    if (lastLine == c.line && !acc.isNull() &&
                        qAbs(acc.top() - px.top()) <= qMax(1, px.height() / 3)) {
                        acc = acc.united(px);
                    } else {
                        if (lastLine >= 0) rects.push_back(acc);
                        acc = px;
                        lastLine = c.line;
                    }
                }
                if (lastLine >= 0) rects.push_back(acc);
            }
        }
        item->setSelectionRects(rects);
    }
}

void PdfViewWidget::selectWordAt(const CaretPos& pos) {
    if (pos.page < 0) return;
    const std::vector<pw::TextChar>* chars = pageChars(pos.page);
    if (chars == nullptr || chars->empty()) return;
    const int count = static_cast<int>(chars->size());
    const int idx = qBound(0, pos.index, count - 1);
    const auto isWordChar = [](const pw::TextChar& c) {
        const QString text = QString::fromStdString(c.text);
        if (text.trimmed().isEmpty()) return false;
        const QChar ch = text.at(0);
        return !ch.isPunct() && !ch.isSpace();  // 标点和空白把词切开
    };
    if (!isWordChar((*chars)[idx])) {
        clearSelection();
        return;
    }
    const int line = (*chars)[idx].line;
    int lo = idx;
    int hi = idx + 1;
    while (lo > 0 && (*chars)[lo - 1].line == line && isWordChar((*chars)[lo - 1])) --lo;
    while (hi < count && (*chars)[hi].line == line && isWordChar((*chars)[hi])) ++hi;
    selAnchor_.page = pos.page;
    selAnchor_.index = lo;
    selFocus_.page = pos.page;
    selFocus_.index = hi;
    selActive_ = true;
    textDrag_ = false;
    updateSelectionOverlays();
}

bool PdfViewWidget::handleTextEvent(QLabel* label, QEvent* event) {
    int index = -1;
    for (std::size_t i = 0; i < pageLabels_.size(); ++i) {
        if (pageLabels_[i] == label) {
            index = static_cast<int>(i);
            break;
        }
    }
    if (index < 0) return false;

    switch (event->type()) {
        case QEvent::MouseButtonPress: {
            auto* me = static_cast<QMouseEvent*>(event);
            if (me->button() != Qt::LeftButton) return false;
            const std::vector<pw::TextChar>* chars = pageChars(index);
            if (chars == nullptr || chars->empty()) return false;  // 扫描件：这页选不中字
            // 按下先记锚点，松手时再看拖动过没有——原地单击等于"取消旧选中"
            const CaretPos pos = caretAt(me->globalPosition().toPoint());
            selAnchor_ = pos;
            selFocus_ = pos;
            selActive_ = false;
            textDrag_ = true;
            updateSelectionOverlays();
            emit selectionStarted();  // 新的一次选择：主窗口把"改字体"的上下文清掉
            return true;
        }
        case QEvent::MouseButtonDblClick: {
            auto* me = static_cast<QMouseEvent*>(event);
            if (me->button() != Qt::LeftButton) return false;
            selectWordAt(caretAt(me->globalPosition().toPoint()));
            return true;
        }
        case QEvent::MouseMove: {
            auto* me = static_cast<QMouseEvent*>(event);
            if (textDrag_ && (me->buttons() & Qt::LeftButton) != 0) {
                const CaretPos pos = caretAt(me->globalPosition().toPoint());
                if (!(pos == selFocus_)) {
                    selFocus_ = pos;
                    selActive_ = hasTextRange();
                    updateSelectionOverlays();
                }
                return true;
            }
            // 悬停：压到文字上就给 I 形光标（和系统里所有能选字的地方一致）
            if (textDrag_) {
                // 松手事件丢了（拖到窗口外再松开）也不能一直当"在拖"，否则光标再也回不来
                textDrag_ = false;
                selActive_ = hasTextRange();
                updateSelectionOverlays();
            }
            const std::vector<pw::TextChar>* chars = pageChars(index);
            const bool overText =
                chars != nullptr && !chars->empty() &&
                hitTestText(*chars, pagePtOfLabel(index, QPointF(me->position())));
            label->setCursor(overText ? Qt::IBeamCursor : Qt::ArrowCursor);
            return false;
        }
        case QEvent::MouseButtonRelease: {
            auto* me = static_cast<QMouseEvent*>(event);
            if (me->button() != Qt::LeftButton || !textDrag_) return false;
            textDrag_ = false;
            selActive_ = hasTextRange();
            if (!selActive_) {
                selAnchor_ = CaretPos();
                selFocus_ = CaretPos();
            }
            updateSelectionOverlays();
            return true;
        }
        case QEvent::Leave:
            if (!textDrag_) label->setCursor(Qt::ArrowCursor);
            return false;
        default:
            break;
    }
    return false;
}

void PdfViewWidget::showHint(const QString& text) {
    hint_->setText(text);
    hint_->show();
    scroll_->hide();
    if (navBar_ != nullptr) navBar_->hide();
}

bool PdfViewWidget::openDocument(const QString& path, QString* error) {
    if (!backend_ || !backend_->available()) {
        if (error != nullptr) {
            *error = QStringLiteral("PDF 后端不可用：%1")
                         .arg(backend_ ? QString::fromStdString(backend_->unavailableReason())
                                       : TR("backend 为空"));
        }
        return false;
    }

    auto opened = backend_->open(pw::fsPath(path.toUtf8().toStdString()));
    if (!opened.ok()) {
        if (error != nullptr) *error = QString::fromStdString(opened.status().toString());
        return false;
    }

    document_ = opened.value();
    path_ = path;
    pageCount_ = document_->info().pageCount;
    currentPage_ = 1;
    scroll_->show();
    hint_->hide();
    buildPages();  // 所有页先占位排好，只见视口附近那几页真的渲染
    // 上次退出时是双页 / 四页版式：打开就把这一屏装进视口，别让默认 150% 把四页撑得到处都是
    if (layoutMode_ != LayoutMode::Single) fitCurrentScreen();
    // 新文档从第 1 页顶部看起：竖直回到顶部、水平居中
    scroll_->verticalScrollBar()->setValue(0);
    QScrollBar* hs = scroll_->horizontalScrollBar();
    hs->setValue(hs->maximum() / 2);
    updateNavBar();
    emit pageChanged(currentPage_, pageCount_);
    emit zoomChanged(zoom_);
    return true;
}

void PdfViewWidget::closeDocument() {
    document_.reset();
    path_.clear();
    pageCount_ = 0;
    currentPage_ = 1;
    clearPages();
    showHint(TR("打开一个 PDF 开始预览"));
    updateNavBar();
}

void PdfViewWidget::clearPages() {
    // 页 label 是橡皮筋的父对象：重建页面时橡皮筋跟着没了，指针一起清掉
    rubber_.clear();
    dragging_ = false;
    // 换文档 / 重载派生件：逐字版面和选中都失效了（版面里存的是旧文档的字）
    pageText_.clear();
    selActive_ = false;
    textDrag_ = false;
    selAnchor_ = CaretPos();
    selFocus_ = CaretPos();
    for (QLabel* label : pageLabels_) {
        label->deleteLater();
    }
    pageLabels_.clear();
    pageRendered_.clear();
    pageWpt_.clear();
    pageHpt_.clear();
    screenTop_.clear();
    screenLeft_.clear();
    screenW_.clear();
    screenH_.clear();
    canvasW_ = 0;
    canvasH_ = 0;
    pageLock_ = -1;
}

void PdfViewWidget::buildPages() {
    clearPages();
    if (!document_ || pageCount_ <= 0) return;

    pageWpt_.reserve(pageCount_);
    pageHpt_.reserve(pageCount_);
    for (int i = 0; i < pageCount_; ++i) {
        pw::PageInfo info;
        if (!document_->pageInfo(i, &info).ok() || info.widthPt <= 0.0 || info.heightPt <= 0.0) {
            // 单页信息读不出来时按 A4 处理，至少让版式不断
            pageWpt_.push_back(612.0);
            pageHpt_.push_back(792.0);
        } else {
            pageWpt_.push_back(info.widthPt);
            pageHpt_.push_back(info.heightPt);
        }
    }

    for (int i = 0; i < pageCount_; ++i) {
        auto* label = new PageItem(canvas_);
        label->setObjectName(QStringLiteral("pageItem"));
        label->setAlignment(Qt::AlignCenter);
        label->setAutoFillBackground(true);
        label->setBackgroundRole(QPalette::Base);
        label->setTextInteractionFlags(Qt::NoTextInteraction);
        // 悬停要按位置换光标（文字上给 I 形），不装鼠标跟踪就收不到不带按键的移动
        label->setMouseTracking(true);
        // 还没渲染时只显示页码，用户能看出这是第几页、也知道正在往下滚
        label->setText(TR("第 %1 页").arg(i + 1));
        label->setStyleSheet(QStringLiteral("QLabel { background: #ffffff; color: #999999; }"));
        if (selectMode_) label->setCursor(Qt::CrossCursor);
        // 框选要靠页面 label 上的鼠标事件，不装过滤器就收不到
        label->installEventFilter(this);
        // 页的位置是自己 setGeometry 摆的，不走布局：布局会顺带 show() 新加的 child，
        // 少了这一步，父件（画布）已经可见时新建的 child 默认是隐藏的——
        // 表现就是画布一片灰、几何断言却全绿（隐藏件照样有 geometry）。
        label->show();
        pageLabels_.push_back(label);
        pageRendered_.push_back(false);
    }

    applyZoomToPages();
    updateVisiblePages();
    updateSelectionOverlays();
}

void PdfViewWidget::applyZoomToPages() {
    if (pageLabels_.empty()) return;
    // 先按当前 zoom + 版式把每一屏的位置算出来，页的几何直接从表里取
    layoutScreens();
    for (int i = 0; i < static_cast<int>(pageLabels_.size()); ++i) {
        pageLabels_[i]->setGeometry(pageRectInCanvas(i));
        pageLabels_[i]->clear();
        pageLabels_[i]->setText(TR("第 %1 页").arg(i + 1));
        pageRendered_[i] = false;
    }
    // 画布尺寸自己算准，别指望 QScrollArea 帮忙：widgetResizable=false 时它会把
    // 画布压在视口大小，滚条就永远出不来，也就没法"一直往下拉"
    canvas_->setMinimumSize(canvasW_, canvasH_);
    canvas_->resize(canvasW_, canvasH_);
    // 位图全被清掉了：选中块按新尺寸重算（还没渲染的页本来也不画）
    updateSelectionOverlays();
}

void PdfViewWidget::relayoutPages() {
    if (pageLabels_.empty() || scroll_ == nullptr) return;
    // 页尺寸没变（还是那个 zoom），只是画布要跟着视口重新铺满 / 居中：
    // 走这里而不是 applyZoomToPages，免得把已经渲染好的位图全清掉重画
    layoutScreens();
    for (int i = 0; i < static_cast<int>(pageLabels_.size()); ++i) {
        pageLabels_[i]->setGeometry(pageRectInCanvas(i));
    }
    canvas_->setMinimumSize(canvasW_, canvasH_);
    canvas_->resize(canvasW_, canvasH_);
    updateVisiblePages();
    updateSelectionOverlays();
}

void PdfViewWidget::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    relayoutPages();
}

// ---------------------------------------------------------------------------
// 版式几何：单页 / 双页 / 四页共用一套"屏"模型//
// 一屏里摆 pagesPerScreen() 页（单页 1 竖排、双页 2 并排、四页 2×2），屏与屏之间
// 竖着摞起来就是整叠画布。所有坐标都由 zoom 和页尺寸直接算出来（不读 geometry），
// 这样刚建完页、布局还没跑的时候跳页 / 判当前页也不会算错。
// ---------------------------------------------------------------------------

int PdfViewWidget::pagesPerScreen() const {
    return static_cast<int>(layoutMode_);
}

int PdfViewWidget::screenGap() const {
    // 四页的 2×2 是一组：组间缝宽一点，才不会看成四列连续的长条
    return layoutMode_ == LayoutMode::Quad ? kQuadScreenGap : kPageGap;
}

int PdfViewWidget::pagePxW(int index) const {
    if (index < 0 || index >= static_cast<int>(pageWpt_.size())) return 1;
    return qMax(1, int(pageWpt_[index] * zoom_ + 0.5));
}

int PdfViewWidget::pagePxH(int index) const {
    if (index < 0 || index >= static_cast<int>(pageHpt_.size())) return 1;
    return qMax(1, int(pageHpt_[index] * zoom_ + 0.5));
}

void PdfViewWidget::layoutScreens() {
    screenTop_.clear();
    screenLeft_.clear();
    screenW_.clear();
    screenH_.clear();
    const int count = static_cast<int>(pageLabels_.size());
    if (count == 0) {
        canvasW_ = 0;
        canvasH_ = 0;
        return;
    }
    const int K = pagesPerScreen();
    const int cols = (K == 1) ? 1 : 2;
    const int rows = K / cols;
    const int screens = (count + K - 1) / K;
    screenW_.resize(screens);
    screenH_.resize(screens);
    int maxWidth = 0;
    for (int s = 0; s < screens; ++s) {
        int colW[2] = {0, 0};
        int rowH[2] = {0, 0};
        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                const int idx = s * K + r * cols + c;
                if (idx >= count) continue;
                // 尺寸不一的页：列宽 / 行高取该列 / 行里最大的，页再各自居中留白
                colW[c] = qMax(colW[c], pagePxW(idx));
                rowH[r] = qMax(rowH[r], pagePxH(idx));
            }
        }
        int w = 0;
        for (int c = 0; c < cols; ++c) w += colW[c];
        // 最后一页落单（奇数页 / 四页版式余 1~3 页）时不要把它那侧的页缝也算进屏宽，
        // 否则这一屏整页会往左偏半个缝
        if (colW[1] > 0) w += kPageGap;
        int h = 0;
        for (int r = 0; r < rows; ++r) h += rowH[r];
        if (rowH[1] > 0) h += kPageGap;
        screenW_[s] = w;
        screenH_[s] = h;
        maxWidth = qMax(maxWidth, w);
    }
    // 屏竖着摞；每屏在画布里水平居中（页宽不一时窄屏也不会贴左边）
    const int gap = screenGap();
    // 双页 / 四页缩放后内容常常比视口窄：画布至少铺满视口宽，灰色底板才不会在左右露白边
    int totalH = kPageMargin;
    for (int s = 0; s < screens; ++s) totalH += screenH_[s] + gap;
    int contentW = maxWidth + 2 * kPageMargin;
    if (scroll_ != nullptr && scroll_->viewport() != nullptr) {
        contentW = qMax(contentW, scroll_->viewport()->width());
    }
    canvasW_ = contentW;
    canvasH_ = qMax(totalH - gap + kPageMargin,
                    scroll_ ? scroll_->viewport()->height() : 0);
    screenTop_.resize(screens);
    screenLeft_.resize(screens);
    int y = kPageMargin;
    for (int s = 0; s < screens; ++s) {
        screenTop_[s] = y;
        screenLeft_[s] = (canvasW_ - screenW_[s]) / 2;
        y += screenH_[s] + gap;
    }
}

QRect PdfViewWidget::pageRectInCanvas(int index) const {
    const int count = static_cast<int>(pageLabels_.size());
    if (index < 0 || index >= count) return QRect();
    const int K = pagesPerScreen();
    const int cols = (K == 1) ? 1 : 2;
    const int rows = K / cols;
    const int s = index / K;
    if (s < 0 || s >= static_cast<int>(screenTop_.size())) return QRect();

    // 这一屏的列宽 / 行高（和 layoutScreens 同一套算法）
    int colW[2] = {0, 0};
    int rowH[2] = {0, 0};
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const int idx = s * K + r * cols + c;
            if (idx >= count) continue;
            colW[c] = qMax(colW[c], pagePxW(idx));
            rowH[r] = qMax(rowH[r], pagePxH(idx));
        }
    }
    const int pos = index % K;
    int x = screenLeft_[s];
    for (int c = 0; c < pos % cols; ++c) x += colW[c] + kPageGap;
    int y = screenTop_[s];
    for (int r = 0; r < pos / cols; ++r) y += rowH[r] + kPageGap;
    return QRect(x, y, pagePxW(index), pagePxH(index));
}

int PdfViewWidget::pageIndexAtCanvasPos(const QPoint& pos) const {
    const int count = static_cast<int>(pageLabels_.size());
    if (count <= 0) return -1;
    // 1) 纵向正压在某几页上（同一行可能有两页）：横向取"还没越过它的最右一页"，
    //    也就是点落在栏间缝里时归左页
    int inRow = -1;
    int firstInRow = -1;
    for (int i = 0; i < count; ++i) {
        const QRect r = pageRectInCanvas(i);
        if (r.isEmpty() || pos.y() < r.top() || pos.y() >= r.bottom()) continue;
        if (firstInRow < 0) firstInRow = i;
        if (r.contains(pos)) return i;
        if (pos.x() >= r.left()) inRow = i;
    }
    if (inRow >= 0) return inRow;
    if (firstInRow >= 0) return firstInRow;
    // 2) 落在页边距 / 页缝里：取"底边还没越过它"的第一页（缝算下一页的头），
    //    这样 showPage 把页顶滚到视口顶部后，当前页正好是刚跳过去的那页
    for (int i = 0; i < count; ++i) {
        if (pageRectInCanvas(i).bottom() > pos.y()) return i;
    }
    return count - 1;  // 拖到最后一页下面
}

void PdfViewWidget::fitCurrentScreen() {
    // 先按当前 zoom 量一次屏尺寸，再按比例把这一屏缩放到正好装进视口
    layoutScreens();
    if (screenW_.empty()) return;
    const int screen = qBound(0, (currentPage_ - 1) / pagesPerScreen(),
                              static_cast<int>(screenW_.size()) - 1);
    const int sbExtent =
        scroll_->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, scroll_) + 2;
    const int availW = qMax(64, scroll_->viewport()->width() - 4 - sbExtent - 2 * kPageMargin);
    const int availH =
        qMax(64, scroll_->viewport()->height() - 4 - sbExtent - 2 * kPageMargin - screenGap());
    const double scale = qMin(availW / qMax(1.0, double(screenW_[screen])),
                              availH / qMax(1.0, double(screenH_[screen])));
    zoom_ = qBound(0.08, zoom_ * scale, 8.0);
    applyZoomToPages();  // 新 zoom 下重设每页几何（内含 layoutScreens）
}

void PdfViewWidget::setLayoutMode(LayoutMode mode) {
    if (mode == layoutMode_) {
        updateLayoutButton();
        return;
    }
    layoutMode_ = mode;
    updateLayoutButton();
    if (!document_ || pageLabels_.empty()) {
        // 还没打开文档：只记状态，等 openDocument 按这个版式排页
        emit layoutModeChanged(pagesPerScreen());
        return;
    }

    // 单页 = 一页、双页 = 两页并排、四页 = 2×2：切版式时把这一屏缩放到正好装进视口，
    // 三种版式一眼就能看出差别（想再放大照旧 Ctrl+滚轮）
    fitCurrentScreen();

    // 回到当前页所在的那一屏顶部，水平方向把这一屏居中
    const int s = qBound(0, (currentPage_ - 1) / pagesPerScreen(),
                         static_cast<int>(screenTop_.size()) - 1);
    scroll_->verticalScrollBar()->setValue(qMax(0, screenTop_[s] - kPageMargin));
    QScrollBar* hs = scroll_->horizontalScrollBar();
    hs->setValue(qBound(hs->minimum(),
                        screenLeft_[s] + screenW_[s] / 2 - scroll_->viewport()->width() / 2,
                        hs->maximum()));
    // 换版式后视口顶部可能是同屏的另一页：锁定用户正在看的那一页
    pageLock_ = currentPage_;
    updateVisiblePages();
    updateNavBar();
    emit layoutModeChanged(pagesPerScreen());
    emit zoomChanged(zoom_);
}

void PdfViewWidget::updateLayoutButton() {
    if (layoutBtn_ == nullptr) return;
    const char* name = "单页";
    switch (layoutMode_) {
        case LayoutMode::Duo: name = "双页"; break;
        case LayoutMode::Quad: name = "四页"; break;
        case LayoutMode::Single:
        default: name = "单页"; break;
    }
    layoutBtn_->setText(TR(name) + QStringLiteral(" ▾"));
    for (int i = 0; i < layoutActs_.size(); ++i) {
        QAction* act = layoutActs_[i];
        if (act == nullptr) continue;
        const int actPages = i == 0 ? 1 : (i == 1 ? 2 : 4);
        act->setChecked(actPages == pagesPerScreen());
    }
}

void PdfViewWidget::updateVisiblePages() {
    if (!document_ || pageLabels_.empty()) return;
    QWidget* viewport = scroll_->viewport();
    // 画布原点在视口坐标系里的位置（滚动后是负值）；反过来就是视口在画布上的矩形
    const QPoint canvasInViewport = canvas_->mapTo(viewport, QPoint(0, 0));
    const QRect visible(-canvasInViewport.x(), -canvasInViewport.y(), viewport->width(),
                        viewport->height());

    // 页位置按数据算（与 showPage 同源）：布局没跑完时 QLabel::geometry() 全是 0，
    // 按它会把所有页都判成"在视口附近"，一次性渲染整份文档。
    for (int i = 0; i < static_cast<int>(pageLabels_.size()); ++i) {
        // 上下（和左右）各多看 400px：滚过去之前先把位图备好
        const QRect near = pageRectInCanvas(i).adjusted(-kPrefetchPx, -kPrefetchPx, kPrefetchPx,
                                                        kPrefetchPx);
        const bool isNear = near.intersects(visible);
        if (isNear && !pageRendered_[i]) {
            renderPageAt(i);
        } else if (!isNear && pageRendered_[i]) {
            // 离得远的页把位图放掉，80 页文档滚一遍也不会把内存吃满
            pageLabels_[i]->clear();
            pageLabels_[i]->setText(TR("第 %1 页").arg(i + 1));
            pageRendered_[i] = false;
        }
    }
    // 这一轮把新页渲染出来了（或把远处的页放了）：选中块跟着位图重新贴一遍
    updateSelectionOverlays();
}

void PdfViewWidget::renderPageAt(int index) {
    if (!document_ || index < 0 || index >= static_cast<int>(pageLabels_.size())) return;
    pw::RasterImage image;
    pw::Status status = document_->renderPage(index, static_cast<float>(zoom_), &image);
    if (!status.ok()) {
        pageLabels_[index]->setText(QString::fromStdString(status.toString()));
        return;
    }
    QImage qimage(image.rgba.data(), image.width, image.height, image.width * 4,
                  QImage::Format_RGBA8888);
    pageLabels_[index]->setPixmap(QPixmap::fromImage(qimage));
    pageRendered_[index] = true;
}

void PdfViewWidget::syncCurrentPage() {
    if (!document_ || pageLabels_.empty()) return;
    QScrollBar* vs = scroll_->verticalScrollBar();
    QWidget* viewport = scroll_->viewport();
    const QPoint canvasInViewport = canvas_->mapTo(viewport, QPoint(0, 0));
    const int topY = -canvasInViewport.y();
    // 视口左上角（往下 1px）落在哪页就是当前页；双页/四页时它自然是这一屏的左上那页
    const int probe = pageIndexAtCanvasPos(QPoint(-canvasInViewport.x() + 1, topY + 1));
    const bool atBottom = topY + viewport->height() >= canvas_->height() - 2 && vs->maximum() > 0;
    int target = currentPage_ - 1;  // 0 基
    int reference = probe;          // 判断"锁还在不在同一屏"用的参照页
    if (topY <= 0) {
        target = 0;
        reference = 0;
    } else if (atBottom) {
        // 已经拉到底：算最后一页，不然离页脚还缺点距离时会被判成倒数第二页
        target = pageCount_ - 1;
        reference = pageCount_ - 1;
    } else if (probe >= 0) {
        target = probe;
    }
    // showPage 跳过来的那一页锁着：多页版式下视口顶部可能是同屏的另一页（比如四页版式跳到
    // 第 4 页，顶部看到的是第 3 页），锁只要还落在同一屏里就一直算"当前页"，滚出这一屏才放开
    if (pageLock_ >= 0 && reference >= 0) {
        const int K = pagesPerScreen();
        if ((pageLock_ - 1) / K == reference / K) {
            target = pageLock_ - 1;
        } else {
            pageLock_ = -1;
        }
    }
    const int page = qBound(1, target + 1, pageCount_);
    if (page == currentPage_) return;
    currentPage_ = page;
    updateNavBar();
    emit pageChanged(currentPage_, pageCount_);
}

void PdfViewWidget::zoomAt(double zoom, const QPoint& viewportPos) {
    if (!document_) {
        zoom_ = qBound(0.08, zoom, 8.0);
        emit zoomChanged(zoom_);
        return;
    }

    // 记下锚点落在整叠画布上的相对位置（0..1），重排后按同一比例反推滚动条位置
    QScrollBar* hs = scroll_->horizontalScrollBar();
    QScrollBar* vs = scroll_->verticalScrollBar();
    const int cw = qMax(1, canvas_->width());
    const int ch = qMax(1, canvas_->height());
    const double rx = qBound(0.0, (hs->value() + viewportPos.x()) / double(cw), 1.0);
    const double ry = qBound(0.0, (vs->value() + viewportPos.y()) / double(ch), 1.0);

    zoom_ = qBound(0.08, zoom, 8.0);
    render();

    hs->setValue(int(rx * canvas_->width()) - viewportPos.x());
    vs->setValue(int(ry * canvas_->height()) - viewportPos.y());
    updateVisiblePages();
    updateNavBar();
    emit zoomChanged(zoom_);
}

void PdfViewWidget::setZoom(double zoom) {
    // 工具栏按钮没有鼠标位置，用视口中心当锚点
    const QPoint center(scroll_->viewport()->width() / 2, scroll_->viewport()->height() / 2);
    zoomAt(zoom, center);
}

void PdfViewWidget::zoomIn() {
    zoomAt(nextZoomUp(zoom_), QPoint(scroll_->viewport()->width() / 2, scroll_->viewport()->height() / 2));
}

void PdfViewWidget::zoomOut() {
    zoomAt(nextZoomDown(zoom_), QPoint(scroll_->viewport()->width() / 2, scroll_->viewport()->height() / 2));
}

void PdfViewWidget::fitWidth() {
    if (!document_ || screenW_.empty()) return;
    const int screen = qBound(0, (currentPage_ - 1) / pagesPerScreen(),
                              static_cast<int>(screenW_.size()) - 1);
    const int sbExtent = scroll_->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, scroll_) + 2;
    // 连续滚动时竖直滚条基本一直在，它会吃掉十几像素宽度；画布两侧还各留了 12px 页边距，
    // 这两笔都必须先扣掉，否则算出的"刚好贴合"会冒出横向滚动条。
    // 屏宽是当前 zoom 下量出来的 px，按比例缩放就是"这一屏刚好铺满视口宽"
    const int fitW = qMax(64, scroll_->viewport()->width() - 4 - sbExtent - 2 * kPageMargin);
    setZoom(zoom_ * fitW / qMax(1.0, double(screenW_[screen])));
}

void PdfViewWidget::fitPage() {
    if (!document_ || screenW_.empty()) return;
    const int screen = qBound(0, (currentPage_ - 1) / pagesPerScreen(),
                              static_cast<int>(screenW_.size()) - 1);
    const int sbExtent = scroll_->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, scroll_) + 2;
    // 一屏装进视口：宽高都扣掉滚条、页面控件外的留白和屏间缝。
    // 单页 = 整页、双页 = 两页并排、四页 = 2×2，都按"当前这一屏"算
    const int availW = qMax(64, scroll_->viewport()->width() - 4 - sbExtent - 2 * kPageMargin);
    const int availH =
        qMax(64, scroll_->viewport()->height() - 4 - sbExtent - screenGap() - 2 * kPageMargin);
    setZoom(zoom_ * qMin(availW / qMax(1.0, double(screenW_[screen])),
                         availH / qMax(1.0, double(screenH_[screen]))));
}

QLabel* PdfViewWidget::pageLabelAt(int page) const {
    if (page < 1 || page > static_cast<int>(pageLabels_.size())) return nullptr;
    return pageLabels_[static_cast<std::size_t>(page - 1)];
}

int PdfViewWidget::verticalScrollValue() const {
    return scroll_ != nullptr ? scroll_->verticalScrollBar()->value() : 0;
}

void PdfViewWidget::setVerticalScrollValue(int value) {
    if (scroll_ == nullptr) return;
    scroll_->verticalScrollBar()->setValue(value);
    updateVisiblePages();
    syncCurrentPage();
}

void PdfViewWidget::showPage(int page1) {
    if (!document_ || pageLabels_.empty()) return;
    if (page1 < 1) page1 = 1;
    if (page1 > pageCount_) page1 = pageCount_;
    currentPage_ = page1;
    // 记住用户跳到哪页：多页版式下这一屏的左上页可能不是它，别被同步逻辑改回去
    pageLock_ = page1;

    // 先把这一页渲染出来，再滚到它所在那一屏的顶部（不是滚到画布最上面）
    renderPageAt(page1 - 1);
    // 屏顶位置按数据算，不读 QLabel::geometry()：刚 openDocument / buildPages 之后布局还没跑，
    // geometry 全是 0，按它算就会滚回顶部——这就是"改完跳回首页"的来源。
    const int screen = qBound(0, (page1 - 1) / pagesPerScreen(),
                              static_cast<int>(screenTop_.size()) - 1);
    scroll_->verticalScrollBar()->setValue(qMax(0, screenTop_[screen] - kPageMargin));
    // 水平方向把这一屏居中（单页时画布比视口窄，滚动条最大值是 0，这句等于没动）
    QScrollBar* hs = scroll_->horizontalScrollBar();
    hs->setValue(qBound(hs->minimum(),
                        screenLeft_[screen] + screenW_[screen] / 2 -
                            scroll_->viewport()->width() / 2,
                        hs->maximum()));
    updateVisiblePages();
    updateNavBar();
    emit pageChanged(currentPage_, pageCount_);
}

void PdfViewWidget::render() {
    if (!document_) return;
    applyZoomToPages();
    updateVisiblePages();
}
