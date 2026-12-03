#include "SignaturePad.h"
#include "I18nUi.h"

#include <algorithm>
#include <cmath>

#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>

namespace {

// 折线 → 平滑曲线：每段用"当前点"作控制点、相邻两点中点为终点。
// 采样点很少时也不会画出硬折角，手感接近真实的笔。
QPainterPath strokePath(const QPolygonF& points) {
    QPainterPath path;
    if (points.isEmpty()) return path;
    if (points.size() == 1) {
        // 一个点：画一个与笔宽同直径的圆点（drawEllipse 的半径由调用方按笔宽给）
        path.addEllipse(points.first(), 0.01, 0.01);
        return path;
    }
    path.moveTo(points.first());
    for (int i = 1; i + 1 < points.size(); ++i) {
        const QPointF mid = (points[i] + points[i + 1]) / 2.0;
        path.quadTo(points[i], mid);
    }
    path.lineTo(points.last());
    return path;
}

QPen strokePen(const QColor& color, int width) {
    QPen pen(color, std::max(1, width));
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    return pen;
}

}  // namespace

SignaturePad::SignaturePad(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("signaturePad"));
    setMinimumSize(420, 180);
    setCursor(Qt::CrossCursor);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

void SignaturePad::clearStrokes() {
    strokes_.clear();
    current_.clear();
    update();
    emit strokesChanged();
}

void SignaturePad::undoStroke() {
    if (!current_.isEmpty()) {
        current_.clear();
        update();
        emit strokesChanged();
        return;
    }
    if (strokes_.isEmpty()) return;
    strokes_.removeLast();
    update();
    emit strokesChanged();
}

void SignaturePad::setPenColor(const QColor& color) {
    if (!color.isValid()) return;
    penColor_ = color;
    emit strokesChanged();  // 只影响之后的笔画与导出，但让预览跟着刷新
}

void SignaturePad::setPenWidth(int width) {
    penWidth_ = std::clamp(width, 1, 24);
}

void SignaturePad::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    // 纸面：纯白 + 一条浅色签名基线
    p.fillRect(rect(), QColor(QStringLiteral("#FFFFFF")));
    p.setPen(QPen(QColor(QStringLiteral("#D8DCE3")), 1, Qt::DashLine));
    const double baseline = height() * 0.76;
    p.drawLine(QPointF(24, baseline), QPointF(width() - 24, baseline));

    if (isEmpty()) {
        p.setPen(QColor(QStringLiteral("#9AA3AF")));
        QFont hintFont = font();
        hintFont.setPointSizeF(hintFont.pointSizeF() + 1.0);
        p.setFont(hintFont);
        p.drawText(rect(), Qt::AlignCenter, TR("在此手写签名"));
    }

    p.setPen(strokePen(penColor_, penWidth_));
    for (const QPolygonF& stroke : strokes_) {
        if (stroke.size() == 1) {
            p.drawPoint(stroke.first());
        } else {
            p.drawPath(strokePath(stroke));
        }
    }
    if (!current_.isEmpty()) {
        if (current_.size() == 1) {
            p.drawPoint(current_.first());
        } else {
            p.drawPath(strokePath(current_));
        }
    }

    // 边框
    p.setPen(QPen(QColor(QStringLiteral("#C9CFD8")), 1));
    p.setBrush(Qt::NoBrush);
    p.drawRect(rect().adjusted(0, 0, -1, -1));
}

void SignaturePad::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }
    current_.clear();
    current_.append(event->position());
    update();
}

void SignaturePad::mouseMoveEvent(QMouseEvent* event) {
    if ((event->buttons() & Qt::LeftButton) == 0 || current_.isEmpty()) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    const QPointF pos = event->position();
    // 抬笔前抖动 0.4px 以内不记点，避免一笔写成上千个点
    if (!current_.isEmpty() && QLineF(current_.last(), pos).length() < 0.4) return;
    current_.append(pos);
    update();
}

void SignaturePad::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton) {
        QWidget::mouseReleaseEvent(event);
        return;
    }
    if (!current_.isEmpty()) {
        strokes_.append(current_);
        current_.clear();
        update();
        emit strokesChanged();
    }
}

QRectF SignaturePad::inkBounds() const {
    QRectF bounds;
    bool first = true;
    for (const QPolygonF& stroke : strokes_) {
        for (const QPointF& point : stroke) {
            if (first) {
                bounds = QRectF(point, QSizeF(0, 0));
                first = false;
            } else {
                bounds.setLeft(std::min(bounds.left(), point.x()));
                bounds.setTop(std::min(bounds.top(), point.y()));
                bounds.setRight(std::max(bounds.right(), point.x()));
                bounds.setBottom(std::max(bounds.bottom(), point.y()));
            }
        }
    }
    return bounds;
}

QImage SignaturePad::toImage() const {
    if (strokes_.isEmpty()) return QImage();

    QRectF bounds = inkBounds();
    if (bounds.isNull() && bounds.width() <= 0.0 && bounds.height() <= 0.0) {
        // 只有孤立点：给一个最小包围盒，否则会导出 0×0
        bounds = QRectF(bounds.topLeft() - QPointF(1, 1), QSizeF(2, 2));
    }
    const double pad = std::max(8.0, penWidth_ * 3.0);
    bounds.adjust(-pad, -pad, pad, pad);

    // 导出按 4 倍分辨率画，插到 A4 页面上也只有几百 pt 宽，够清晰；
    // 长边封顶 2000px，避免用户把窗口拉得很大时导出巨图。
    double scale = 4.0;
    const double maxSide = 2000.0;
    const double longest = std::max(bounds.width(), bounds.height());
    if (longest * scale > maxSide) scale = maxSide / longest;

    const int w = std::max(1, static_cast<int>(std::ceil(bounds.width() * scale)));
    const int h = std::max(1, static_cast<int>(std::ceil(bounds.height() * scale)));

    QImage image(w, h, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);

    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.scale(scale, scale);
    p.translate(-bounds.topLeft());
    p.setPen(strokePen(penColor_, penWidth_));
    for (const QPolygonF& stroke : strokes_) {
        if (stroke.size() == 1) {
            p.drawPoint(stroke.first());
        } else {
            p.drawPath(strokePath(stroke));
        }
    }
    p.end();
    return image;
}
