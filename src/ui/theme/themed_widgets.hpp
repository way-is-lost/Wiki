#pragma once

#include <QAbstractItemView>
#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QListView>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPen>
#include <QRect>
#include <QStyle>
#include <QStyleOptionButton>
#include <QStyleOptionComboBox>

namespace wiki::ui::theme {

/**
 * @brief QComboBox subclass that paints a crisp stroked chevron inside its
 *        drop-down indicator and avoids native popup reveal flicker.
 */
class ThemedComboBox : public QComboBox {
public:
    explicit ThemedComboBox(QWidget* parent = nullptr) : QComboBox(parent) {}

    void setArrowColors(const QColor& enabled_color,
                        const QColor& disabled_color) noexcept {
        arrow_color_ = enabled_color;
        disabled_arrow_color_ = disabled_color;
        update();
    }

    void showPopup() override {
        if (QAbstractItemView* popup_view = view(); popup_view != nullptr) {
            if (auto* list_view = qobject_cast<QListView*>(popup_view); list_view != nullptr) {
                list_view->setUniformItemSizes(true);
            }
            popup_view->style()->unpolish(popup_view);
            popup_view->style()->polish(popup_view);
            popup_view->ensurePolished();
            popup_view->updateGeometry();
        }
        QComboBox::showPopup();
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QComboBox::paintEvent(event);

        QStyleOptionComboBox opt;
        initStyleOption(&opt);

        QRect arrow_rect = style()->subControlRect(
            QStyle::CC_ComboBox, &opt, QStyle::SC_ComboBoxArrow, this);
        if (!arrow_rect.isValid() || arrow_rect.width() < 6 ||
            arrow_rect.height() < 6 || arrow_rect.width() > 48) {
            const QRect edit_rect = style()->subControlRect(
                QStyle::CC_ComboBox, &opt, QStyle::SC_ComboBoxEditField, this);
            const int right_gap =
                edit_rect.isValid() ? (width() - edit_rect.right() - 1) : 24;
            const int zone_w =
                (right_gap >= 14 && right_gap <= 44) ? right_gap : 24;
            arrow_rect = QRect(width() - zone_w, 0, zone_w, height());
        }

        const QColor chevron_color = [this]() {
            if (isEnabled()) {
                return arrow_color_.isValid()
                           ? arrow_color_
                           : palette().color(QPalette::Active, QPalette::ButtonText);
            }
            return disabled_arrow_color_.isValid()
                       ? disabled_arrow_color_
                       : palette().color(QPalette::Disabled, QPalette::ButtonText);
        }();

        const qreal cx = static_cast<qreal>(arrow_rect.x()) +
                         static_cast<qreal>(arrow_rect.width()) * 0.5;
        const qreal cy = static_cast<qreal>(arrow_rect.y()) +
                         static_cast<qreal>(arrow_rect.height()) * 0.5;
        const qreal half_w = 4.0;
        const qreal half_h = 2.0;

        QPainterPath path;
        path.moveTo(cx - half_w, cy - half_h);
        path.lineTo(cx, cy + half_h);
        path.lineTo(cx + half_w, cy - half_h);

        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        const QPen pen(chevron_color, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        painter.setPen(pen);
        painter.setBrush(Qt::NoBrush);
        painter.drawPath(path);
    }

private:
    QColor arrow_color_;
    QColor disabled_arrow_color_;
};

/**
 * @brief QCheckBox subclass that draws a crisp theme-contrasted checkmark glyph
 *        inside QStyle::SE_CheckBoxIndicator when checked.
 */
class ThemedCheckBox : public QCheckBox {
public:
    explicit ThemedCheckBox(QWidget* parent = nullptr) : QCheckBox(parent) {}
    explicit ThemedCheckBox(const QString& text, QWidget* parent = nullptr)
        : QCheckBox(text, parent) {}

    void setCheckColors(const QColor& check_glyph,
                        const QColor& disabled_glyph) noexcept {
        check_color_ = check_glyph;
        disabled_check_color_ = disabled_glyph;
        update();
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QCheckBox::paintEvent(event);

        if (!isChecked()) {
            return;
        }

        QStyleOptionButton opt;
        initStyleOption(&opt);
        QRect ind = style()->subElementRect(QStyle::SE_CheckBoxIndicator, &opt, this);
        if (!ind.isValid() || ind.width() < 8 || ind.height() < 8) {
            return;
        }

        const QColor glyph_color = [this]() {
            if (isEnabled()) {
                return check_color_.isValid()
                           ? check_color_
                           : palette().color(QPalette::Active, QPalette::HighlightedText);
            }
            return disabled_check_color_.isValid()
                       ? disabled_check_color_
                       : palette().color(QPalette::Disabled, QPalette::HighlightedText);
        }();

        const qreal x = static_cast<qreal>(ind.x());
        const qreal y = static_cast<qreal>(ind.y());
        const qreal w = static_cast<qreal>(ind.width());
        const qreal h = static_cast<qreal>(ind.height());

        QPainterPath check;
        check.moveTo(x + 0.24 * w, y + 0.52 * h);
        check.lineTo(x + 0.43 * w, y + 0.72 * h);
        check.lineTo(x + 0.78 * w, y + 0.30 * h);

        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        const QPen pen(glyph_color, 1.85, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        painter.setPen(pen);
        painter.setBrush(Qt::NoBrush);
        painter.drawPath(check);
    }

private:
    QColor check_color_;
    QColor disabled_check_color_;
};

}  // namespace wiki::ui::theme
