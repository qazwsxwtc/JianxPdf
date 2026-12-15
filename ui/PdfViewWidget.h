#pragma once

#include <QPointer>
#include <QPointF>
#include <QRect>
#include <QRubberBand>
#include <QString>
#include <QVector>
#include <QWidget>
#include <memory>
#include <vector>

#include "jianxpdf/pdf_backend.hpp"

class QAction;
class QLabel;
class QMouseEvent;
class QResizeEvent;
class QRubberBand;
class QScrollArea;
class QSpinBox;
class QToolButton;

// PDF 预览控件：只依赖 core 的 IPdfBackend 接口，不直接碰 MuPDF。
// 换成 web 壳时，这一整块被前端 canvas 替代，core 侧不需要任何改动。
//
// 连续滚动：画布按**版式**把页排成一屏一屏（页与页之间留 14px 缝），拖着滚动条/滚轮就能
// 一直往下滚到最后一页；只有落在视口附近（±400px）的页才真正渲染成位图，
// 其它页先按页面尺寸占位并标出页码，滚过去再补渲染，所以 80 页的文档也不会一次吃掉几百 MB。
// 当前页按"视口顶部落在哪一页"自动更新，页码框和页面都跟着走。
//
// 版式（LayoutMode）：单页 = 一屏 1 页（竖排，就是原来的连续滚动）；双页 = 一屏 2 页并排；
// 四页 = 一屏 2×2 四页。屏与屏之间竖着摞，滚动是连续的；切换版式时自动把"当前这一屏"
// 缩放到正好装进视口（和"适应窗口"同一套算法），所以三种版式一眼能看出区别。
//
// 缩放：以视口中心或鼠标位置为锚点，放大不会跳到角落。
// 导航：上一页 / 下一页 / 放大 / 缩小 / [页码] / 总页数 / 百分比 做在一条 `pageNav` 里，
// 由主窗口挂到**状态栏**（和任务进度同一行），预览区自己不再占一行；最右边有折叠按钮。
class PdfViewWidget : public QWidget {
    Q_OBJECT

public:
    explicit PdfViewWidget(std::shared_ptr<pw::IPdfBackend> backend, QWidget* parent = nullptr);

    // ---- 页面版式：单页 / 双页 / 四页（一屏显示几页、怎么摆）----
    enum class LayoutMode { Single = 1, Duo = 2, Quad = 4 };
    // 切版式：重排页面并把当前这一屏缩放到正好装进视口；没打开文档时只记状态
    void setLayoutMode(LayoutMode mode);
    LayoutMode layoutMode() const { return layoutMode_; }

    bool openDocument(const QString& path, QString* error);
    void closeDocument();
    void setZoom(double zoom);
    void showPage(int page1);
    // 放大 / 缩小一档（固定档位，反复点击会停在整档上，不会飘成 1.2345）
    void zoomIn();
    void zoomOut();
    // 让页面宽度刚好填满视口 / 整页放进视口（右下角滚动条随之消失）
    void fitWidth();
    void fitPage();
    // 底部导航条收起 / 展开（状态会被主窗口写进 INI，下次启动沿用）
    bool isNavCollapsed() const;
    void setNavCollapsed(bool collapsed);
    // 导航条本身不占预览区的位置：主窗口把它挂到状态栏上（和进度条同一行）
    QWidget* navBar() const { return navBar_; }

    // 当前预览的 PDF 路径（没打开时为空），供"抽取页面"等操作确定源文件
    QString currentPath() const { return path_; }
    // 竖直滚动位置：就地编辑重载同一文档的派生件时，用来把视图留在原处
    // 按页取当前这块页面的控件（1 起）。重载后旧 label 还挂在树上等 deleteLater，
    // 用 findChildren 会挑到旧的，所以需要这个明确的入口。
    QLabel* pageLabelAt(int page) const;
    int verticalScrollValue() const;
    void setVerticalScrollValue(int value);
    // 已打开的文档句柄，页面编辑器直接复用，避免再解析一遍
    std::shared_ptr<pw::IPdfDocument> document() const { return document_; }

    double zoom() const { return zoom_; }
    int pageCount() const { return pageCount_; }
    int currentPage() const { return currentPage_; }
    // 缩放百分比（1.0 = 100%），给工具栏上的标签用
    int zoomPercent() const { return static_cast<int>(zoom_ * 100.0 + 0.5); }
    // 画布里排了多少页（冒烟测试用：应等于 pageCount）
    int pageItemCount() const { return static_cast<int>(pageLabels_.size()); }

    // ---- 在预览上框选一块区域（批注 / 超链接 / 替换图片都用它定位）----
    // 打开框选模式后，在任意页面上按下拖动就能画出一个框，松手时通过 rectSelected
    // 把"第几页 + 显示空间 pt 矩形（左上原点、y 向下）"发给对话框。
    void setSelectMode(bool on);
    bool isSelectMode() const { return selectMode_; }
    int selectedPage() const { return selPage_; }        // 1 基
    QRectF selectedRect() const { return selRect_; }     // 显示空间 pt

    // ---- 在预览上手绘（墨水批注）----
    // 打开后按住左键拖动，路径按 1~2pt 采样，松手通过 inkDrawn 发出显示空间 pt 的点串。
    void setInkMode(bool on);
    bool isInkMode() const { return inkMode_; }

    // ---- 预览里的文字选中 / 复制 ----
    // 普通模式下在页面上按住左键拖动就能选字（逐字对齐、能跨行跨页），鼠标停在文字上会给
    // I 形光标；Ctrl+C 或右键菜单「复制所选文字」把纯文本放进剪贴板，Esc 清掉选中。
    // 扫描件没有文字层时选不中（后端返回空版面），此时这页仍是普通预览。
    bool hasSelection() const;
    QString selectedText() const;  // 行间用 \n，跨页再补一个 \n
    int copySelection();           // 复制并返回字符数（0 = 没选中，剪贴板不动）
    void clearSelection();
    // 选中的文字按"行块"给出来（页号 1 基 + 显示空间 pt 矩形）：主窗口拿它直接做
    // 高亮 / 下划线 / 删除线 / 波浪线，或者当"改这里的文字"的目标范围。
    // 同一行已经合并成一条，跨页的选中会包含多页的块；没有选中时返回空表。
    struct SelectionBlock {
        int page = 1;   // 1 基
        QRectF rect;    // 显示空间 pt
        QString text;   // 这一行选中的文字（重写这一行时用，行内的空格已经补齐）
        double size = 0;  // 这一行原来的字号（pt）：改字体时按它重排，字号才不会越改越小
    };
    QVector<SelectionBlock> selectionBlocks() const;
    // 按矩形把选区重新框出来（页号 1 基、显示空间 pt）。改完字体原地重排之后，
    // 主窗口拿它把刚才那段重新选上，用户才能接着调下一项。
    void selectRect(int page, const QRectF& rect);
    // 某页第一个字在页面控件里的位置（像素；空矩形 = 这页没有文字层）。
    // 版面坐标不对外暴露，冒烟测试拿它去点一个"确定压在字上"的位置。
    QRect firstCharRect(int page1) const;

signals:
    void pageChanged(int page, int total);
    void zoomChanged(double zoom);
    // 版式换了（参数是"一屏几页"：1 / 2 / 4），主窗口拿它同步菜单勾选
    void layoutModeChanged(int pagesPerScreen);
    // 框选完成（page 为 1 基页号，rect 为显示空间 pt）
    void rectSelected(int page, QRectF rect);
    // 手绘完成（page 1 基；points 是显示空间 pt 的折线）
    void inkDrawn(int page, const QVector<QPointF>& points);
    // 在某一页上右键（page 1 基；globalPos 给主窗口弹就地编辑菜单用）
    void contextMenuRequested(int page, QPoint globalPos);
    // 预览里选中的文字已进剪贴板（主窗口拿去写日志）
    void selectionCopied(const QString& text);
    // 在页面上重新按下、开始选新的一段（主窗口据此把"改字体"的上下文清掉）
    void selectionStarted();

protected:
    // Ctrl + 滚轮缩放：滚轮事件落在 QScrollArea 的 viewport 上，只能靠事件过滤器拦
    bool eventFilter(QObject* watched, QEvent* event) override;
    // 预览区尺寸变了（拖窗口 / 收展侧栏）：画布要跟着铺满视口，页的位置得重排一次
    void resizeEvent(QResizeEvent* event) override;

private:
    // 重排所有页（按当前 zoom 算像素尺寸）并刷新可见页
    void render();
    // 只重算页几何 / 画布尺寸，不清位图（窗口尺寸变化时用，避免重排把已渲染的页丢掉）
    void relayoutPages();
    void showHint(const QString& text);
    // 以 viewportPos（视口坐标）为锚点缩放：缩放前后该点对应的页面位置不动
    void zoomAt(double zoom, const QPoint& viewportPos);
    // 底部那条导航横条：建一次，之后只更新页码/缩放文字
    void createNavBar();
    void updateNavBar();

    // --- 连续滚动相关 ---
    void buildPages();            // 打开文档后按页数建占位 label
    void clearPages();            // 关文档时清掉
    void applyZoomToPages();      // 按当前 zoom + 版式给每页定几何并清掉旧位图
    void updateVisiblePages();    // 只渲染视口附近那几页，远处页释放位图
    void renderPageAt(int index); // 真正渲染第 index 页
    void syncCurrentPage();       // 视口顶部落在哪页就是当前页

    // --- 版式几何（单页 / 双页 / 四页共用一套"屏"模型）---
    // 一屏几页：1 = 单页竖排，2 = 双页并排，4 = 2×2
    int pagesPerScreen() const;
    // 屏与屏之间的竖向间距：四页一屏更大，2×2 一组才看得出来
    int screenGap() const;
    int pagePxW(int index) const;  // 页在当前 zoom 下的像素宽/高
    int pagePxH(int index) const;
    // 按当前版式算每屏的顶/左偏移、屏尺寸和画布总尺寸（applyZoomToPages 里调）
    void layoutScreens();
    // 把当前这一屏缩放到正好装进视口（切换版式 / 打开文档时用）
    void fitCurrentScreen();
    // 页 index 在画布坐标里的矩形（数据算，不读 geometry：布局没跑完时 geometry 全是 0）
    QRect pageRectInCanvas(int index) const;
    // 画布坐标里的一个点落在哪一页（0 基；行内取"还没越过它的最右一页"，缝里取最近的）
    int pageIndexAtCanvasPos(const QPoint& pos) const;
    // 导航条上的版式按钮：文字 = 当前版式，点开是单页/双页/四页三选一
    void updateLayoutButton();
    // 在某个页面 label 上处理框选的按下 / 拖动 / 松手，返回 true 表示已消费事件
    bool handleSelectEvent(QLabel* label, QEvent* event);
    // 手绘：同一条鼠标轨迹采样成折线
    bool handleInkEvent(QLabel* label, QEvent* event);

    // --- 文字选中 ---
    // 一页的逐字版面：第一次在这页上选字时才向后端要，之后一直留着（一页几 KB）
    struct PageText {
        bool loaded = false;
        std::vector<pw::TextChar> chars;
    };
    // 插入位：page 是 0 基页号，index ∈ [0, 该页字数]；page = -1 表示没落在任何页上
    struct CaretPos {
        int page = -1;
        int index = 0;
        bool valid() const { return page >= 0; }
        bool operator==(const CaretPos& other) const {
            return page == other.page && index == other.index;
        }
    };

    const std::vector<pw::TextChar>* pageChars(int index) const;
    // 页面控件上的一个全局坐标 → 插入位（落在页缝里按上下取近的一页）
    CaretPos caretAt(const QPoint& globalPos) const;
    // 页坐标 pt → 该页的插入位（先定在哪一栏、再挑纵向最近的行，最后看横向落在第几个字中间）
    // hintIndex 是拖动的锚点字符下标：鼠标还在同一栏里时只在这一栏里找，双栏页才不会串栏
    int charIndexAt(const std::vector<pw::TextChar>& chars, const QPointF& pt,
                    int hintIndex = -1) const;
    // 光标点是不是压在文字上（悬停换 I 形光标用，比逐字精确命中放宽一点）
    bool hitTestText(const std::vector<pw::TextChar>& chars, const QPointF& pt) const;
    // 把 anchor / focus 排成阅读顺序
    void orderedSelection(CaretPos* from, CaretPos* to) const;
    // 起止之间到底有没有字（长度为零的选中按"没选"处理）
    bool hasTextRange() const;
    void selectWordAt(const CaretPos& pos);
    void updateSelectionOverlays();
    // pt（显示空间）↔ 页面控件像素。页面位图被降采样时 label 里是居中留白的，
    // 所以不能简单乘 zoom，必须按位图实际尺寸和位置换算。
    void pageScale(int page, double* sx, double* sy, QPointF* offset) const;
    QRect labelRectOfPt(int page, const pw::RectD& rect) const;
    QPointF pagePtOfLabel(int page, const QPointF& pos) const;
    // 普通模式下的选字 / 悬停光标，返回 true 表示已消费事件
    bool handleTextEvent(QLabel* label, QEvent* event);

    std::shared_ptr<pw::IPdfBackend> backend_;
    std::shared_ptr<pw::IPdfDocument> document_;
    QString path_;
    QScrollArea* scroll_ = nullptr;
    QWidget* canvas_ = nullptr;
    QLabel* hint_ = nullptr;
    std::vector<QLabel*> pageLabels_;
    std::vector<bool> pageRendered_;
    std::vector<double> pageWpt_;
    std::vector<double> pageHpt_;

    // --- 版式状态 ---
    LayoutMode layoutMode_ = LayoutMode::Single;
    // 每屏在画布里的位置（layoutScreens 算出来，页矩形 O(1) 查表）
    std::vector<int> screenTop_;   // 屏顶 y（画布坐标，含上边距）
    std::vector<int> screenLeft_;  // 屏左 x（屏在画布里水平居中后）
    std::vector<int> screenW_;     // 屏宽 / 屏高（不含页边距）
    std::vector<int> screenH_;
    int canvasW_ = 0;              // 画布总尺寸（含四周 12px 页边距）
    int canvasH_ = 0;
    // showPage 跳到哪一页就记哪一页：多页版式下视口顶部可能是同屏的另一页，
    // 用户跳过来的那一页要一直显示成"当前页"，直到滚出这一屏为止
    int pageLock_ = -1;            // 1 基，-1 = 没有锁定
    QWidget* navBar_ = nullptr;
    // 组与组之间的竖线：收起时跟着一起藏，别留半截线在那儿
    std::vector<QWidget*> navSeparators_;
    QToolButton* prevBtn_ = nullptr;
    QToolButton* nextBtn_ = nullptr;
    QToolButton* zoomInBtn_ = nullptr;
    QToolButton* zoomOutBtn_ = nullptr;
    QToolButton* foldBtn_ = nullptr;
    QSpinBox* pageSpin_ = nullptr;
    QLabel* pageTotal_ = nullptr;
    QLabel* zoomText_ = nullptr;
    // 版式切换按钮（单页/双页/四页三选一的下拉）
    QToolButton* layoutBtn_ = nullptr;
    QVector<QAction*> layoutActs_;
    bool navCollapsed_ = false;
    double zoom_ = 1.5;
    int pageCount_ = 0;
    int currentPage_ = 1;

    // 框选状态
    bool selectMode_ = false;
    bool dragging_ = false;
    QPoint dragOrigin_;
    // 橡皮筋的父对象是页 label，而 label 会随重载整批重建：
    // 必须用 QPointer，否则指向已销毁的 QRubberBand（上一版就是"连改几次崩掉"的根子）
    QPointer<QRubberBand> rubber_;
    int selPage_ = 1;
    QRectF selRect_;

    // 手绘状态
    bool inkMode_ = false;
    bool inkDrawing_ = false;
    int inkPage_ = 1;
    QVector<QPointF> inkPoints_;

    // 文字选中状态：anchors 是按下那一刻的插入位，focus 跟着鼠标走
    mutable std::vector<PageText> pageText_;
    CaretPos selAnchor_;
    CaretPos selFocus_;
    bool selActive_ = false;   // 松开鼠标后还留着的那段才算"选中"
    bool textDrag_ = false;    // 正在按着左键拖（此时还不能算选中，可能是单击）
};

