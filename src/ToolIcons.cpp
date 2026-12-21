#include "ToolIcons.h"

#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPolygonF>

#include <cmath>
#include <numbers>

namespace scopeone::ui
{
    namespace
    {
        // Draws one icon on a square of 20 units, which the painter has scaled to the pixmap
        void drawTool(QPainter& painter, ToolIconKind kind, const QColor& color)
        {
            QPen pen(color);
            pen.setWidthF(1.5);
            pen.setCapStyle(Qt::RoundCap);
            pen.setJoinStyle(Qt::RoundJoin);
            painter.setPen(pen);
            painter.setBrush(Qt::NoBrush);

            // Small filled squares mark the corners and ends that can be dragged
            const auto handle = [&painter, &color](const QPointF& center)
            {
                painter.save();
                painter.setPen(Qt::NoPen);
                painter.setBrush(color);
                painter.drawRect(QRectF(center.x() - 1.6, center.y() - 1.6, 3.2, 3.2));
                painter.restore();
            };

            switch (kind)
            {
            case ToolIconKind::Select:
            {
                // The arrow of a mouse pointer
                QPolygonF arrow;
                arrow << QPointF(5.0, 3.0) << QPointF(5.0, 15.5) << QPointF(8.2, 12.3)
                      << QPointF(10.6, 17.2) << QPointF(12.6, 16.2) << QPointF(10.2, 11.4)
                      << QPointF(14.6, 11.4);
                painter.drawPolygon(arrow);
                break;
            }
            case ToolIconKind::Rectangle:
                painter.drawRect(QRectF(3.0, 5.0, 14.0, 10.0));
                break;
            case ToolIconKind::Line:
                painter.drawLine(QPointF(4.0, 16.0), QPointF(16.0, 4.0));
                handle(QPointF(4.0, 16.0));
                handle(QPointF(16.0, 4.0));
                break;
            case ToolIconKind::Open:
            {
                // A folder with a tab
                QPainterPath folder;
                folder.moveTo(2.5, 5.0);
                folder.lineTo(8.0, 5.0);
                folder.lineTo(9.8, 7.0);
                folder.lineTo(17.5, 7.0);
                folder.lineTo(17.5, 15.5);
                folder.lineTo(2.5, 15.5);
                folder.closeSubpath();
                painter.drawPath(folder);
                break;
            }
            case ToolIconKind::Live:
            {
                // A play triangle in a ring
                painter.drawEllipse(QRectF(2.5, 2.5, 15.0, 15.0));
                QPolygonF triangle;
                triangle << QPointF(8.2, 6.6) << QPointF(8.2, 13.4) << QPointF(13.6, 10.0);
                painter.save();
                painter.setPen(Qt::NoPen);
                painter.setBrush(color);
                painter.drawPolygon(triangle);
                painter.restore();
                break;
            }
            case ToolIconKind::Snap:
            {
                // A camera
                painter.drawRoundedRect(QRectF(2.5, 6.0, 15.0, 10.0), 1.5, 1.5);
                painter.drawLine(QPointF(7.0, 6.0), QPointF(8.2, 3.8));
                painter.drawLine(QPointF(8.2, 3.8), QPointF(11.8, 3.8));
                painter.drawLine(QPointF(11.8, 3.8), QPointF(13.0, 6.0));
                painter.drawEllipse(QPointF(10.0, 11.0), 3.0, 3.0);
                break;
            }
            case ToolIconKind::Autofocus:
            {
                // The corner brackets of a focus frame around a point, as on camera finders
                const qreal a = 2.5;
                const qreal b = 17.5;
                const qreal l = 4.5;
                painter.drawLine(QPointF(a, a + l), QPointF(a, a));
                painter.drawLine(QPointF(a, a), QPointF(a + l, a));
                painter.drawLine(QPointF(b - l, a), QPointF(b, a));
                painter.drawLine(QPointF(b, a), QPointF(b, a + l));
                painter.drawLine(QPointF(b, b - l), QPointF(b, b));
                painter.drawLine(QPointF(b, b), QPointF(b - l, b));
                painter.drawLine(QPointF(a + l, b), QPointF(a, b));
                painter.drawLine(QPointF(a, b), QPointF(a, b - l));
                painter.drawEllipse(QPointF(10.0, 10.0), 2.5, 2.5);
                break;
            }
            case ToolIconKind::AutoExposure:
            {
                // A sun, the sign of exposure on cameras: a disc with eight rays
                painter.drawEllipse(QPointF(10.0, 10.0), 3.5, 3.5);
                for (int i = 0; i < 8; ++i)
                {
                    const qreal angle = i * std::numbers::pi / 4.0;
                    const QPointF direction(std::cos(angle), std::sin(angle));
                    painter.drawLine(QPointF(10.0, 10.0) + 6.0 * direction, QPointF(10.0, 10.0) + 8.0 * direction);
                }
                break;
            }
            case ToolIconKind::Halt:
                // A red square, the stop of the bench instruments, whatever the theme. An octagon at
                // this size looked round, the same as the record disc.
                painter.save();
                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor(0xd0, 0x40, 0x3a));
                painter.drawRoundedRect(QRectF(3.5, 3.5, 13.0, 13.0), 1.5, 1.5);
                painter.restore();
                break;
            case ToolIconKind::Record:
                // A red disc, whatever the theme
                painter.save();
                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor(0xd0, 0x40, 0x3a));
                painter.drawEllipse(QPointF(10.0, 10.0), 6.0, 6.0);
                painter.restore();
                break;
            case ToolIconKind::Contrast:
            {
                // A circle with one half filled
                painter.drawEllipse(QRectF(2.5, 2.5, 15.0, 15.0));
                QPainterPath half;
                half.moveTo(10.0, 2.5);
                half.arcTo(QRectF(2.5, 2.5, 15.0, 15.0), 90.0, 180.0);
                half.closeSubpath();
                painter.save();
                painter.setPen(Qt::NoPen);
                painter.setBrush(color);
                painter.drawPath(half);
                painter.restore();
                break;
            }
            }
        }

        QPixmap render(ToolIconKind kind, const QColor& color, qreal devicePixelRatio, int size)
        {
            QPixmap pixmap(QSize(size, size) * devicePixelRatio);
            pixmap.setDevicePixelRatio(devicePixelRatio);
            pixmap.fill(Qt::transparent);
            QPainter painter(&pixmap);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.scale(size / 20.0, size / 20.0);
            drawTool(painter, kind, color);
            return pixmap;
        }
    }

    QIcon toolIcon(ToolIconKind kind, const QPalette& palette, qreal devicePixelRatio, int size)
    {
        QIcon icon;
        icon.addPixmap(render(kind, palette.color(QPalette::Active, QPalette::ButtonText), devicePixelRatio, size),
                       QIcon::Normal);
        icon.addPixmap(render(kind, palette.color(QPalette::Disabled, QPalette::ButtonText), devicePixelRatio, size),
                       QIcon::Disabled);
        return icon;
    }
}
