#pragma once

#include <QLayout>
#include <QWidget>

#include <algorithm>
#include <vector>

namespace chatterino {

/// Chillerino: lays widgets out in centred rows of at most `perRow` visible
/// widgets, starting a new row underneath for the rest. Hidden widgets don't
/// count.
class RowWrapLayout : public QLayout
{
public:
    explicit RowWrapLayout(int perRow = 6, QWidget *parent = nullptr)
        : QLayout(parent)
        , perRow_(std::max(1, perRow))
    {
        this->setSpacing(4);
        this->setContentsMargins(0, 0, 0, 0);
    }

    ~RowWrapLayout() override
    {
        while (auto *item = this->takeAt(0))
        {
            delete item;
        }
    }

    void addItem(QLayoutItem *item) override
    {
        this->items_.push_back(item);
    }

    int count() const override
    {
        return static_cast<int>(this->items_.size());
    }

    QLayoutItem *itemAt(int index) const override
    {
        if (index < 0 || index >= this->count())
        {
            return nullptr;
        }
        return this->items_[static_cast<size_t>(index)];
    }

    QLayoutItem *takeAt(int index) override
    {
        if (index < 0 || index >= this->count())
        {
            return nullptr;
        }
        auto *item = this->items_[static_cast<size_t>(index)];
        this->items_.erase(this->items_.begin() + index);
        return item;
    }

    Qt::Orientations expandingDirections() const override
    {
        return {};
    }

    QSize sizeHint() const override
    {
        return this->layoutRows(nullptr, 0);
    }

    QSize minimumSize() const override
    {
        return this->layoutRows(nullptr, 0);
    }

    void setGeometry(const QRect &rect) override
    {
        QLayout::setGeometry(rect);
        this->layoutRows(&rect, rect.width());
    }

private:
    std::vector<std::vector<QLayoutItem *>> rows() const
    {
        std::vector<std::vector<QLayoutItem *>> rows;
        for (auto *item : this->items_)
        {
            if (item->isEmpty())
            {
                continue;
            }
            if (rows.empty() ||
                static_cast<int>(rows.back().size()) >= this->perRow_)
            {
                rows.emplace_back();
            }
            rows.back().push_back(item);
        }
        return rows;
    }

    /// Places the items when `rect` is given; returns the size needed
    QSize layoutRows(const QRect *rect, int availableWidth) const
    {
        const auto margins = this->contentsMargins();
        const int spacing = std::max(0, this->spacing());
        int y = margins.top() + (rect != nullptr ? rect->y() : 0);
        int widest = 0;
        int totalHeight = margins.top() + margins.bottom();
        const auto rows = this->rows();
        for (size_t r = 0; r < rows.size(); ++r)
        {
            const auto &row = rows[r];
            int rowWidth = 0;
            int rowHeight = 0;
            for (auto *item : row)
            {
                const auto hint = item->sizeHint();
                rowWidth += hint.width();
                rowHeight = std::max(rowHeight, hint.height());
            }
            rowWidth += spacing * static_cast<int>(row.size() - 1);
            widest = std::max(widest, rowWidth);

            if (rect != nullptr)
            {
                const int inner =
                    availableWidth - margins.left() - margins.right();
                int x = rect->x() + margins.left() +
                        std::max(0, (inner - rowWidth) / 2);
                for (auto *item : row)
                {
                    const auto hint = item->sizeHint();
                    item->setGeometry(QRect(x,
                                            y + (rowHeight - hint.height()) / 2,
                                            hint.width(), hint.height()));
                    x += hint.width() + spacing;
                }
            }
            y += rowHeight + spacing;
            totalHeight += rowHeight + (r + 1 < rows.size() ? spacing : 0);
        }
        return {widest + margins.left() + margins.right(), totalHeight};
    }

    std::vector<QLayoutItem *> items_;
    int perRow_;
};

}  // namespace chatterino
