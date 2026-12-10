#pragma once

#include <QAbstractItemView>
#include <QAction>
#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QFont>
#include <QFrame>
#include <QHeaderView>
#include <QLineEdit>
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
#include <QStyleOptionHeader>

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
            popup_view->setFrameShape(QFrame::NoFrame);
            if (auto* container_frame = qobject_cast<QFrame*>(popup_view->parentWidget());
                container_frame != nullptr) {
                container_frame->setFrameShape(QFrame::NoFrame);
                container_frame->setContentsMargins(0, 0, 0, 0);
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

/**
 * @brief QHeaderView subclass that paints clean section labels and a crisp
 *        stroked sort chevron with explicit reserved space (zero text overlap).
 */
class ThemedHeaderView : public QHeaderView {
public:
    explicit ThemedHeaderView(Qt::Orientation orientation, QWidget* parent = nullptr)
        : QHeaderView(orientation, parent) {}

    void setSortIndicatorColors(const QColor& active_color,
                                const QColor& text_color) noexcept {
        active_color_ = active_color;
        text_color_ = text_color;
        if (viewport() != nullptr) {
            viewport()->update();
        }
    }

protected:
    void paintSection(QPainter* painter, const QRect& rect, int logicalIndex) const override {
        if (painter == nullptr || !rect.isValid()) {
            return;
        }

        painter->save();
        QStyleOptionHeader opt;
        initStyleOption(&opt);
        opt.rect = rect;
        opt.section = logicalIndex;
        opt.text.clear();
        opt.sortIndicator = QStyleOptionHeader::None;
        style()->drawControl(QStyle::CE_HeaderSection, &opt, painter, this);

        const bool is_sorted =
            isSortIndicatorShown() && (sortIndicatorSection() == logicalIndex);

        if (model() != nullptr) {
            const QString title =
                model()->headerData(logicalIndex, orientation(), Qt::DisplayRole).toString();
            const QVariant align_var =
                model()->headerData(logicalIndex, orientation(), Qt::TextAlignmentRole);
            const Qt::Alignment align =
                align_var.isValid()
                    ? static_cast<Qt::Alignment>(align_var.toInt())
                    : Qt::Alignment(Qt::AlignLeft | Qt::AlignVCenter);

            const int right_inset = is_sorted ? 22 : 8;
            const QRect text_rect = rect.adjusted(8, 0, -right_inset, 0);
            if (text_rect.isValid()) {
                QFont hdr_font = font();
                hdr_font.setWeight(QFont::DemiBold);
                const QColor label_color =
                    is_sorted
                        ? (palette().color(QPalette::Active, QPalette::Text))
                        : (text_color_.isValid()
                               ? text_color_
                               : palette().color(QPalette::Active, QPalette::PlaceholderText));
                painter->setFont(hdr_font);
                painter->setPen(label_color);
                painter->drawText(text_rect, static_cast<int>(align), title);
            }
        }

        if (is_sorted) {
            const QColor chevron_color =
                active_color_.isValid()
                    ? active_color_
                    : palette().color(QPalette::Active, QPalette::Link);
            const qreal cx = static_cast<qreal>(rect.right()) - 10.0;
            const qreal cy = static_cast<qreal>(rect.y()) +
                             static_cast<qreal>(rect.height()) * 0.5;
            const qreal half_w = 3.5;
            const qreal half_h = 1.8;

            QPainterPath path;
            if (sortIndicatorOrder() == Qt::AscendingOrder) {
                path.moveTo(cx - half_w, cy + half_h);
                path.lineTo(cx, cy - half_h);
                path.lineTo(cx + half_w, cy + half_h);
            } else {
                path.moveTo(cx - half_w, cy - half_h);
                path.lineTo(cx, cy + half_h);
                path.lineTo(cx + half_w, cy - half_h);
            }

            painter->setRenderHint(QPainter::Antialiasing, true);
            const QPen pen(chevron_color, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            painter->setPen(pen);
            painter->setBrush(Qt::NoBrush);
            painter->drawPath(path);
        }

        painter->restore();
    }

private:
    QColor active_color_;
    QColor text_color_;
};

/**
 * @brief Installs a theme-tinted trailing clear QAction on a QLineEdit in place
 *        of Qt Fusion's native clear button.
 */
[[nodiscard]] inline QAction* installThemedClearAction(QLineEdit* edit, QObject* owner) {
    if (edit == nullptr) {
        return nullptr;
    }
    edit->setClearButtonEnabled(false);
    QAction* clear_act = edit->addAction(QIcon(), QLineEdit::TrailingPosition);
    clear_act->setToolTip(QStringLiteral("Clear"));
    clear_act->setVisible(!edit->text().isEmpty());

    QObject::connect(edit, &QLineEdit::textChanged, owner, [clear_act](const QString& text) {
        clear_act->setVisible(!text.isEmpty());
    });
    QObject::connect(clear_act, &QAction::triggered, owner, [edit]() {
        edit->clear();
        edit->setFocus();
    });
    return clear_act;
}

}  // namespace wiki::ui::theme
