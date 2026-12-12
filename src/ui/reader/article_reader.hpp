#pragma once

#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/theme/font_loader.hpp"
#include "ui/theme/theme_palette.hpp"

#include <QString>
#include <QWidget>

#include <cstdint>
#include <memory>

namespace wiki::ui::reader {

class ArticleReader : public QWidget {
    Q_OBJECT

public:
    explicit ArticleReader(theme::BundledFonts fonts, QWidget* parent = nullptr);
    ~ArticleReader() override;

    void setDataset(const storage::MappedGraphStore* store,
                    const storage::ArticleDatabase* db);
    void applyTheme(const theme::ThemePalette& palette);
    void displayArticle(core::DocId doc_id, bool push_history = true);
    void showEmptyState();

    void setRaceModeLocked(bool locked);
    void setZoomPercent(int percent);
    void goBack();
    void goForward();
    void openFindBar();
    void closeFindBar();

    [[nodiscard]] int zoomPercent() const noexcept;
    [[nodiscard]] core::DocId currentDocId() const noexcept;
    [[nodiscard]] bool canGoBack() const noexcept;
    [[nodiscard]] bool canGoForward() const noexcept;
    [[nodiscard]] bool isRaceModeLocked() const noexcept;
    [[nodiscard]] bool isFindBarVisible() const noexcept;

signals:
    void articleLinkActivated(std::uint32_t doc_id);
    void focusNodeRequested(std::uint32_t doc_id);
    void rawCategorySelected(const QString& category_name);
    void statusMessageRequested(const QString& message, int timeout_ms);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::ui::reader
