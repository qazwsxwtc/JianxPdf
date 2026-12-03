#pragma once

#include <QColor>
#include <QImage>
#include <QPolygonF>
#include <QVector>
#include <QWidget>

// 手写签名板。
//
// 只做一件事：让用户用鼠标 / 触控笔 / 手指写一笔签名，然后把它导成一张
// **透明底 PNG**（笔迹外的像素 alpha = 0），交给 core 叠到 PDF 页面上。
//
// 几个刻意的取舍：
//   * 笔迹按控件像素坐标保存，不做归一化——窗口中途拉伸不会把手感改掉；
//   * 重绘用二次贝塞尔把折线抹圆（鼠标采样点稀疏时不会出现折角）；
//   * 导出时按笔迹包围盒自动裁剪并留一点白边，插到页面上不会带着一大块空图；
//   * 空笔迹返回 isNull() 的 QImage，调用方据此提示"先签名"。
class SignaturePad : public QWidget {
    Q_OBJECT

public:
    explicit SignaturePad(QWidget* parent = nullptr);

    bool isEmpty() const { return strokes_.isEmpty() && current_.isEmpty(); }
    int strokeCount() const { return static_cast<int>(strokes_.size()); }

    void clearStrokes();
    void undoStroke();

    QColor penColor() const { return penColor_; }
    void setPenColor(const QColor& color);
    int penWidth() const { return penWidth_; }
    void setPenWidth(int width);

    // 透明底、已按笔迹裁剪的图像；没写字时返回空图。
    QImage toImage() const;

signals:
    void strokesChanged();

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    QRectF inkBounds() const;

    QVector<QPolygonF> strokes_;
    QPolygonF current_;
    QColor penColor_{QStringLiteral("#101010")};
    int penWidth_ = 3;
};
