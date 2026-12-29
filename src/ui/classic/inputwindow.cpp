/*
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#include "inputwindow.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <limits>
#include <cairo.h>
#include <pango/pango-context.h>
#include <pango/pango-font.h>
#include <pango/pango-layout.h>
#include <pango/pangocairo.h>
#include "fcitx-utils/color.h"
#include "fcitx-utils/log.h"
#include "fcitx/addonmanager.h"
#include "fcitx/inputmethodentry.h"
#include "fcitx/inputpanel.h"
#include "fcitx/instance.h"
#include "fcitx/misc_p.h"
#include "classicui.h"
#include "rimebridge.h"
#include "theme.h"

namespace fcitx::classicui {

namespace {
constexpr int kGridColumns = 5;
constexpr int kGridRows = 5;
constexpr int kGridLimit = 500;

// Only the rime candidate list is driven by the custom navigation.
AddonInstance *rimeFor(Instance *instance, InputContext *inputContext) {
    auto list = inputContext->inputPanel().candidateList();
    if (!list || list->empty() || !list->toBulk() || list->toModifiable() ||
        instance->inputMethod(inputContext) != "rime") {
        return nullptr;
    }
    return instance->addonManager().addon("rime");
}

template <typename F, typename R, typename... Args>
R callRime(AddonInstance *rime, R fallback, Args... args) {
    if (!rime) {
        return fallback;
    }
    try {
        return rime->call<F>(args...);
    } catch (const std::exception &) {
        return fallback;
    }
}
} // namespace

auto newPangoLayout(PangoContext *context) {
    GObjectUniquePtr<PangoLayout> ptr(pango_layout_new(context));
    pango_layout_set_single_paragraph_mode(ptr.get(), false);
    return ptr;
}

static void prepareLayout(cairo_t *cr, PangoLayout *layout) {
    const PangoMatrix *matrix;

    matrix = pango_context_get_matrix(pango_layout_get_context(layout));

    if (matrix) {
        cairo_matrix_t cairo_matrix;

        cairo_matrix_init(&cairo_matrix, matrix->xx, matrix->yx, matrix->xy,
                          matrix->yy, matrix->x0, matrix->y0);

        cairo_transform(cr, &cairo_matrix);
    }
}

static void renderLayout(cairo_t *cr, PangoLayout *layout, int x, int y) {
    auto context = pango_layout_get_context(layout);
    auto *metrics = pango_context_get_metrics(
        context, pango_context_get_font_description(context),
        pango_context_get_language(context));
    auto ascent = pango_font_metrics_get_ascent(metrics);
    pango_font_metrics_unref(metrics);
    auto baseline = pango_layout_get_baseline(layout);
    auto yOffset = PANGO_PIXELS(ascent - baseline);
    cairo_save(cr);

    // Ensure the text are not painting on half pixel.
    cairo_move_to(cr, x, y + yOffset);
    double dx, dy, odx, ody;
    cairo_get_current_point(cr, &dx, &dy);
    // Save old user value
    odx = dx;
    ody = dy;
    // Convert to device and round.
    cairo_user_to_device(cr, &dx, &dy);
    double ndx = std::round(dx);
    double ndy = std::round(dy);
    // Convert back to user and calculate delta.
    cairo_device_to_user(cr, &ndx, &ndy);
    cairo_move_to(cr, x + ndx - odx, y + yOffset + ndy - ody);

    prepareLayout(cr, layout);
    pango_cairo_show_layout(cr, layout);

    cairo_restore(cr);
}

int MultilineLayout::width() const {
    int width = 0;
    for (const auto &layout : lines_) {
        int w, h;
        pango_layout_get_pixel_size(layout.get(), &w, &h);
        width = std::max(width, w);
    }
    return width;
}

void MultilineLayout::render(cairo_t *cr, int x, int y, int lineHeight,
                             bool highlight) {
    for (size_t i = 0; i < lines_.size(); i++) {
        if (highlight) {
            pango_layout_set_attributes(lines_[i].get(),
                                        highlightAttrLists_[i].get());
        } else {
            pango_layout_set_attributes(lines_[i].get(), attrLists_[i].get());
        }
        renderLayout(cr, lines_[i].get(), x, y);
        y += lineHeight;
    }
}

InputWindow::InputWindow(ClassicUI *parent) : parent_(parent) {
    fontMap_.reset(pango_cairo_font_map_new());
    // Although documentation says it is 96 by default, try not rely on this
    // behavior.
    fontMapDefaultDPI_ = pango_cairo_font_map_get_resolution(
        PANGO_CAIRO_FONT_MAP(fontMap_.get()));
    context_.reset(pango_font_map_create_context(fontMap_.get()));
    upperLayout_ = newPangoLayout(context_.get());
    lowerLayout_ = newPangoLayout(context_.get());
}

void InputWindow::insertAttr(PangoAttrList *attrList, TextFormatFlags format,
                             int start, int end, bool highlight) const {
    if (format & TextFormatFlag::Underline) {
        auto *attr = pango_attr_underline_new(PANGO_UNDERLINE_SINGLE);
        attr->start_index = start;
        attr->end_index = end;
        pango_attr_list_insert(attrList, attr);
    }
    if (format & TextFormatFlag::Italic) {
        auto *attr = pango_attr_style_new(PANGO_STYLE_ITALIC);
        attr->start_index = start;
        attr->end_index = end;
        pango_attr_list_insert(attrList, attr);
    }
    if (format & TextFormatFlag::Strike) {
        auto *attr = pango_attr_strikethrough_new(true);
        attr->start_index = start;
        attr->end_index = end;
        pango_attr_list_insert(attrList, attr);
    }
    if (format & TextFormatFlag::Bold) {
        auto *attr = pango_attr_weight_new(PANGO_WEIGHT_BOLD);
        attr->start_index = start;
        attr->end_index = end;
        pango_attr_list_insert(attrList, attr);
    }
    Color color =
        (format & TextFormatFlag::HighLight)
            ? parent_->theme().inputPanelHighlightText()
            : (highlight ? parent_->theme().inputPanelHighlightCandidateText()
                         : parent_->theme().inputPanelText());
    const auto scale = std::numeric_limits<uint16_t>::max();
    auto *attr = pango_attr_foreground_new(
        color.redF() * scale, color.greenF() * scale, color.blueF() * scale);
    attr->start_index = start;
    attr->end_index = end;
    pango_attr_list_insert(attrList, attr);

    if (color.alpha() != 255) {
        auto *alphaAttr =
            pango_attr_foreground_alpha_new(color.alphaF() * scale);
        alphaAttr->start_index = start;
        alphaAttr->end_index = end;
        pango_attr_list_insert(attrList, alphaAttr);
    }

    auto background = parent_->theme().inputPanelHighlight();
    if (format.test(TextFormatFlag::HighLight) && background.alpha() > 0) {
        attr = pango_attr_background_new(background.redF() * scale,
                                         background.greenF() * scale,
                                         background.blueF() * scale);
        attr->start_index = start;
        attr->end_index = end;
        pango_attr_list_insert(attrList, attr);

        if (background.alpha() != 255) {
            auto *alphaAttr =
                pango_attr_background_alpha_new(background.alphaF() * scale);
            alphaAttr->start_index = start;
            alphaAttr->end_index = end;
            pango_attr_list_insert(attrList, alphaAttr);
        }
    }
}

void InputWindow::appendText(std::string &s, PangoAttrList *attrList,
                             PangoAttrList *highlightAttrList,
                             const Text &text) {
    for (size_t i = 0, e = text.size(); i < e; i++) {
        auto start = s.size();
        s.append(text.stringAt(i));
        auto end = s.size();
        if (start == end) {
            continue;
        }
        const auto format = text.formatAt(i);
        insertAttr(attrList, format, start, end, false);
        if (highlightAttrList) {
            insertAttr(highlightAttrList, format, start, end, true);
        }
    }
}

void InputWindow::resizeCandidates(size_t n) {
    while (labelLayouts_.size() < n) {
        labelLayouts_.emplace_back();
    }
    while (candidateLayouts_.size() < n) {
        candidateLayouts_.emplace_back();
    }

    nCandidates_ = n;
}

void InputWindow::setTextToMultilineLayout(InputContext *inputContext,
                                           MultilineLayout &layout,
                                           const Text &text) {
    auto lines = text.splitByLine();
    layout.lines_.clear();
    layout.attrLists_.clear();
    layout.highlightAttrLists_.clear();

    for (const auto &line : lines) {
        layout.lines_.emplace_back(pango_layout_new(context_.get()));
        layout.attrLists_.emplace_back();
        layout.highlightAttrLists_.emplace_back();
        setTextToLayout(inputContext, layout.lines_.back().get(),
                        &layout.attrLists_.back(),
                        &layout.highlightAttrLists_.back(), {line});
    }
}

void InputWindow::setTextToLayout(
    InputContext *inputContext, PangoLayout *layout,
    PangoAttrListUniquePtr *attrList, PangoAttrListUniquePtr *highlightAttrList,
    std::initializer_list<std::reference_wrapper<const Text>> texts) {
    auto *newAttrList = pango_attr_list_new();
    if (attrList) {
        // PangoAttrList does not have "clear()". So when we set new text,
        // we need to create a new one and get rid of old one.
        // We keep a ref to the attrList.
        attrList->reset(pango_attr_list_ref(newAttrList));
    }
    PangoAttrList *newHighlightAttrList = nullptr;
    if (highlightAttrList) {
        newHighlightAttrList = pango_attr_list_new();
        highlightAttrList->reset(newHighlightAttrList);
    }
    std::string line;
    for (const auto &text : texts) {
        appendText(line, newAttrList, newHighlightAttrList, text);
    }

    auto entry = parent_->instance()->inputMethodEntry(inputContext);
    if (*parent_->config().useInputMethodLanguageToDisplayText && entry &&
        !entry->languageCode().empty()) {
        if (auto language =
                pango_language_from_string(entry->languageCode().c_str())) {
            if (newAttrList) {
                auto attr = pango_attr_language_new(language);
                attr->start_index = 0;
                attr->end_index = line.size();
                pango_attr_list_insert(newAttrList, attr);
            }
            if (newHighlightAttrList) {
                auto attr = pango_attr_language_new(language);
                attr->start_index = 0;
                attr->end_index = line.size();
                pango_attr_list_insert(newHighlightAttrList, attr);
            }
        }
    }

    pango_layout_set_text(layout, line.c_str(), line.size());
    pango_layout_set_attributes(layout, newAttrList);
    pango_attr_list_unref(newAttrList);
}

std::pair<int, int> InputWindow::update(InputContext *inputContext) {
    if ((parent_->suspended() &&
         parent_->instance()->currentUI() != "kimpanel") ||
        !inputContext) {
        hoverIndex_ = -1;
        visible_ = false;
        expandable_ = false;
        collapseGrid();
        return {0, 0};
    }
    // | aux up | preedit
    // | aux down
    // | 1 candidate | 2 ...
    // or
    // | aux up | preedit
    // | aux down
    // | candidate 1
    // | candidate 2
    // | candidate 3
    auto *instance = parent_->instance();
    auto &inputPanel = inputContext->inputPanel();
    inputContext_ = inputContext->watch();

    cursor_ = -1;
    auto preedit = instance->outputFilter(inputContext, inputPanel.preedit());
    auto auxUp = instance->outputFilter(inputContext, inputPanel.auxUp());
    pango_layout_set_single_paragraph_mode(upperLayout_.get(), true);
    setTextToLayout(inputContext, upperLayout_.get(), nullptr, nullptr,
                    {auxUp, preedit});
    if (preedit.cursor() >= 0 &&
        static_cast<size_t>(preedit.cursor()) <= preedit.textLength()) {
        cursor_ = preedit.cursor() + auxUp.toString().size();
    }

    auto auxDown = instance->outputFilter(inputContext, inputPanel.auxDown());
    setTextToLayout(inputContext, lowerLayout_.get(), nullptr, nullptr,
                    {auxDown});

    if (expanded_ && (gridKey_.empty() || gridKey_ != gridKeyFor(inputContext))) {
        collapseGrid();
    }
    expandable_ = false;

    if (auto candidateList = inputPanel.candidateList()) {
        // Count non-placeholder candidates.
        int count = 0;

        for (int i = 0, e = candidateList->size(); i < e; i++) {
            const auto &candidate = candidateList->candidate(i);
            if (candidate.isPlaceHolder()) {
                continue;
            }
            count++;
        }
        resizeCandidates(count);

        candidateIndex_ = -1;
        int localIndex = 0;
        for (int i = 0, e = candidateList->size(); i < e; i++) {
            const auto &candidate = candidateList->candidate(i);
            // Skip placeholder.
            if (candidate.isPlaceHolder()) {
                continue;
            }

            if (i == candidateList->cursorIndex()) {
                candidateIndex_ = localIndex;
            }

            Text labelText = candidate.hasCustomLabel()
                                 ? candidate.customLabel()
                                 : candidateList->label(i);

            labelText = instance->outputFilter(inputContext, labelText);
            setTextToMultilineLayout(inputContext, labelLayouts_[localIndex],
                                     labelText);
            auto candidateText =
                instance->outputFilter(inputContext, candidate.text());
            setTextToMultilineLayout(
                inputContext, candidateLayouts_[localIndex], candidateText);
            localIndex++;
        }

        layoutHint_ = candidateList->layoutHint();
        if (auto *pageable = candidateList->toPageable()) {
            hasPrev_ = pageable->hasPrev();
            hasNext_ = pageable->hasNext();
        } else {
            hasPrev_ = false;
            hasNext_ = false;
        }
        bool vertical = *parent_->config().verticalCandidateList;
        if (layoutHint_ == CandidateLayoutHint::Vertical) {
            vertical = true;
        } else if (layoutHint_ == CandidateLayoutHint::Horizontal) {
            vertical = false;
        }
        const int cursor = engineCursor(inputContext);
        expandable_ = nCandidates_ > 0 && (hasNext_ || hasPrev_) &&
                      cursor >= 0 && cursor < kGridLimit && !vertical;
        if (expanded_) {
            if (expandable_) {
                if (gridCellW_ == 0) {
                    // Remember the collapsed bar width so the grid does not
                    // shrink below it.
                    auto *fontDesc = pango_font_description_from_string(
                        parent_->config().font->c_str());
                    pango_context_set_font_description(context_.get(),
                                                       fontDesc);
                    pango_font_description_free(fontDesc);
                    const auto &textMargin =
                        *parent_->theme().inputPanel->textMargin;
                    gridBarW_ = 0;
                    for (size_t i = 0; i < nCandidates_; i++) {
                        labelLayouts_[i].contextChanged();
                        candidateLayouts_[i].contextChanged();
                        gridBarW_ += labelLayouts_[i].width() +
                                     candidateLayouts_[i].width() +
                                     *textMargin.marginLeft +
                                     *textMargin.marginRight;
                    }
                }
                fillGrid(inputContext);
            } else {
                collapseGrid();
            }
        }
    } else {
        nCandidates_ = 0;
        candidateIndex_ = -1;
        hasPrev_ = false;
        hasNext_ = false;
    }

    visible_ = nCandidates_ ||
               pango_layout_get_character_count(upperLayout_.get()) ||
               pango_layout_get_character_count(lowerLayout_.get());
    int width = 0, height = 0;
    if (visible_) {
        std::tie(width, height) = sizeHint();
        if (width <= 0 || height <= 0) {
            width = height = 0;
            visible_ = false;
        }
    }
    return {width, height};
}

std::pair<unsigned int, unsigned int> InputWindow::sizeHint() {
    auto &theme = parent_->theme();
    auto *fontDesc =
        pango_font_description_from_string(parent_->config().font->c_str());
    pango_context_set_font_description(context_.get(), fontDesc);
    pango_font_description_free(fontDesc);
    pango_layout_context_changed(upperLayout_.get());
    pango_layout_context_changed(lowerLayout_.get());
    for (size_t i = 0; i < nCandidates_; i++) {
        labelLayouts_[i].contextChanged();
        candidateLayouts_[i].contextChanged();
    }
    auto *metrics = pango_context_get_metrics(
        context_.get(), pango_context_get_font_description(context_.get()),
        pango_context_get_language(context_.get()));
    auto fontHeight = pango_font_metrics_get_ascent(metrics) +
                      pango_font_metrics_get_descent(metrics);
    pango_font_metrics_unref(metrics);
    fontHeight = PANGO_PIXELS(fontHeight);

    size_t width = 0;
    size_t height = 0;
    auto updateIfLarger = [](size_t &m, size_t n) {
        if (n > m) {
            m = n;
        }
    };
    int w, h;

    const auto &textMargin = *theme.inputPanel->textMargin;
    auto extraW = *textMargin.marginLeft + *textMargin.marginRight;
    auto extraH = *textMargin.marginTop + *textMargin.marginBottom;
    if (pango_layout_get_character_count(upperLayout_.get())) {
        pango_layout_get_pixel_size(upperLayout_.get(), &w, &h);
        height += fontHeight + extraH;
        updateIfLarger(width, w + extraW);
    }
    if (pango_layout_get_character_count(lowerLayout_.get())) {
        pango_layout_get_pixel_size(lowerLayout_.get(), &w, &h);
        height += fontHeight + extraH;
        updateIfLarger(width, w + extraW);
    }

    bool vertical = parent_->config().verticalCandidateList.value();
    if (layoutHint_ == CandidateLayoutHint::Vertical) {
        vertical = true;
    } else if (layoutHint_ == CandidateLayoutHint::Horizontal) {
        vertical = false;
    }

    size_t wholeH = 0, wholeW = 0;
    if (expanded_) {
        if (gridCellW_ == 0) {
            int maxW = 0;
            for (size_t i = 0; i < nCandidates_; i++) {
                gridLabelW_ = std::max(gridLabelW_, labelLayouts_[i].width());
                maxW = std::max(maxW, candidateLayouts_[i].width());
            }
            maxW = std::clamp(maxW, fontHeight * 2, fontHeight * 6);
            gridCellW_ = std::max(gridLabelW_ + maxW + extraW,
                                  gridBarW_ / kGridColumns);
        }
        gridCellH_ = fontHeight + extraH;
        for (size_t i = 0; i < nCandidates_; i++) {
            for (auto &line : candidateLayouts_[i].lines_) {
                pango_layout_set_width(
                    line.get(),
                    (gridCellW_ - extraW - gridLabelW_) * PANGO_SCALE);
                pango_layout_set_ellipsize(line.get(), PANGO_ELLIPSIZE_END);
            }
        }
        int rows = (nCandidates_ + kGridColumns - 1) / kGridColumns;
        wholeW = gridCellW_ * kGridColumns;
        wholeH = gridCellH_ * rows;
    }
    for (size_t i = 0; !expanded_ && i < nCandidates_; i++) {
        size_t candidateW = 0, candidateH = 0;
        if (labelLayouts_[i].characterCount()) {
            candidateW += labelLayouts_[i].width();
            updateIfLarger(candidateH,
                           std::max(1, labelLayouts_[i].size()) * fontHeight +
                               extraH);
        }
        if (candidateLayouts_[i].characterCount()) {
            candidateW += candidateLayouts_[i].width();
            updateIfLarger(
                candidateH,
                std::max(1, candidateLayouts_[i].size()) * fontHeight + extraH);
        }
        candidateW += extraW;

        if (vertical) {
            wholeH += candidateH;
            updateIfLarger(wholeW, candidateW);
        } else {
            wholeW += candidateW;
            updateIfLarger(wholeH, candidateH);
        }
    }
    updateIfLarger(width, wholeW);
    candidatesHeight_ = wholeH;
    height += wholeH;
    const auto &margin = *theme.inputPanel->contentMargin;
    width += *margin.marginLeft + *margin.marginRight;
    height += *margin.marginTop + *margin.marginBottom;

    if (expandable_) {
        width += fontHeight + 8;
    } else if (nCandidates_ && (hasPrev_ || hasNext_)) {
        const auto &prev = theme.loadAction(*theme.inputPanel->prev);
        const auto &next = theme.loadAction(*theme.inputPanel->next);
        if (prev.valid() && next.valid()) {
            width += prev.width() + next.width();
        }
    }

    return {width, height};
}

void InputWindow::paint(cairo_t *cr, unsigned int width, unsigned int height,
                        double scale) {
    cairo_scale(cr, scale, scale);
    auto &theme = parent_->theme();
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    theme.paint(cr, *theme.inputPanel->background, width, height, /*alpha=*/1.0,
                scale);
    const auto &margin = *theme.inputPanel->contentMargin;
    const auto &textMargin = *theme.inputPanel->textMargin;
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_save(cr);

    // Move position to the right place.
    cairo_translate(cr, *margin.marginLeft, *margin.marginTop);
    cairoSetSourceColor(cr, theme.inputPanelText());
    // CLASSICUI_DEBUG() << theme.inputPanel->normalColor->toString();
    auto *metrics = pango_context_get_metrics(
        context_.get(), pango_context_get_font_description(context_.get()),
        pango_context_get_language(context_.get()));
    auto fontHeight = pango_font_metrics_get_ascent(metrics) +
                      pango_font_metrics_get_descent(metrics);
    pango_font_metrics_unref(metrics);
    fontHeight = PANGO_PIXELS(fontHeight);

    size_t currentHeight = 0;
    int w, h;
    auto extraW = *textMargin.marginLeft + *textMargin.marginRight;
    auto extraH = *textMargin.marginTop + *textMargin.marginBottom;
    if (pango_layout_get_character_count(upperLayout_.get())) {
        renderLayout(cr, upperLayout_.get(), *textMargin.marginLeft,
                     *textMargin.marginTop);
        pango_layout_get_pixel_size(upperLayout_.get(), &w, &h);
        PangoRectangle pos;
        if (cursor_ >= 0) {
            pango_layout_get_cursor_pos(upperLayout_.get(), cursor_, &pos,
                                        nullptr);

            cairo_save(cr);
            cairo_set_line_width(cr, 2);
            auto offsetX = pango_units_to_double(pos.x);
            cairo_move_to(cr, *textMargin.marginLeft + offsetX + 1,
                          *textMargin.marginTop);
            cairo_line_to(cr, *textMargin.marginLeft + offsetX + 1,
                          *textMargin.marginTop + fontHeight);
            cairo_stroke(cr);
            cairo_restore(cr);
        }
        currentHeight += fontHeight + extraH;
    }
    if (pango_layout_get_character_count(lowerLayout_.get())) {
        renderLayout(cr, lowerLayout_.get(), *textMargin.marginLeft,
                     *textMargin.marginTop + currentHeight);
        pango_layout_get_pixel_size(lowerLayout_.get(), &w, nullptr);
        currentHeight += fontHeight + extraH;
    }

    bool vertical = parent_->config().verticalCandidateList.value();
    if (layoutHint_ == CandidateLayoutHint::Vertical) {
        vertical = true;
    } else if (layoutHint_ == CandidateLayoutHint::Horizontal) {
        vertical = false;
    }

    candidateRegions_.clear();
    candidateRegions_.reserve(nCandidates_);
    size_t wholeW = 0, wholeH = 0;

    // size of text = textMargin + actual text size.
    // HighLight = HighLight margin + TEXT.
    // Click region = HighLight - click

    if (expanded_) {
        paintGrid(cr, currentHeight, fontHeight, scale);
    }
    for (size_t i = 0; !expanded_ && i < nCandidates_; i++) {
        int x, y;
        if (vertical) {
            x = 0;
            y = currentHeight + wholeH;
        } else {
            x = wholeW;
            y = currentHeight;
        }
        x += *textMargin.marginLeft;
        y += *textMargin.marginTop;
        int labelW = 0, labelH = 0, candidateW = 0, candidateH = 0;
        if (labelLayouts_[i].characterCount()) {
            labelW = labelLayouts_[i].width();
            labelH = fontHeight * labelLayouts_[i].size();
        }
        if (candidateLayouts_[i].characterCount()) {
            candidateW = candidateLayouts_[i].width();
            candidateH = fontHeight * candidateLayouts_[i].size();
        }
        int vheight;
        if (vertical) {
            vheight = std::max({fontHeight, labelH, candidateH});
            wholeH += vheight + extraH;
        } else {
            vheight = candidatesHeight_ - extraH;
            wholeW += candidateW + labelW + extraW;
        }
        const auto &highlightMargin = *theme.inputPanel->highlight->margin;
        const auto &clickMargin = *theme.inputPanel->highlight->clickMargin;
        auto highlightWidth = labelW + candidateW;
        if (*theme.inputPanel->fullWidthHighlight && vertical) {
            // Last candidate, fill.
            highlightWidth = width - *margin.marginLeft - *margin.marginRight -
                             *textMargin.marginRight - *textMargin.marginLeft;
        }
        const int highlightIndex = highlight();
        bool highlight = false;
        if (highlightIndex >= 0 && i == static_cast<size_t>(highlightIndex)) {
            cairo_save(cr);
            cairo_translate(cr, x - *highlightMargin.marginLeft,
                            y - *highlightMargin.marginTop);
            theme.paint(cr, *theme.inputPanel->highlight,
                        highlightWidth + *highlightMargin.marginLeft +
                            *highlightMargin.marginRight,
                        vheight + *highlightMargin.marginTop +
                            *highlightMargin.marginBottom,
                        /*alpha=*/1.0, scale);
            cairo_restore(cr);
            highlight = true;
        }
        Rect candidateRegion;
        candidateRegion
            .setPosition(*margin.marginLeft + x - *highlightMargin.marginLeft +
                             *clickMargin.marginLeft,
                         *margin.marginTop + y - *highlightMargin.marginTop +
                             *clickMargin.marginTop)
            .setSize(highlightWidth + *highlightMargin.marginLeft +
                         *highlightMargin.marginRight -
                         *clickMargin.marginLeft - *clickMargin.marginRight,
                     vheight + *highlightMargin.marginTop +
                         *highlightMargin.marginBottom -
                         *clickMargin.marginTop - *clickMargin.marginBottom);
        candidateRegions_.push_back(candidateRegion);
        if (labelLayouts_[i].characterCount()) {
            labelLayouts_[i].render(cr, x, y, fontHeight, highlight);
        }
        if (candidateLayouts_[i].characterCount()) {
            candidateLayouts_[i].render(cr, x + labelW, y, fontHeight,
                                        highlight);
        }
    }
    cairo_restore(cr);

    prevRegion_ = Rect();
    nextRegion_ = Rect();
    expandRegion_ = Rect();
    if (expandable_ && !candidateRegions_.empty()) {
        const int slot = fontHeight + 8;
        const auto &first = candidateRegions_.front();
        int size = std::clamp(static_cast<int>(first.height()), fontHeight,
                              slot);
        int x = width - *margin.marginRight - slot + (slot - size) / 2;
        int y = first.top() + (first.height() - size) / 2;
        expandRegion_.setPosition(x, y);
        expandRegion_.setSize(size, size);
        paintExpandButton(cr, x, y, size);
    } else if (nCandidates_ && (hasPrev_ || hasNext_)) {
        const auto &prev = theme.loadAction(*theme.inputPanel->prev);
        const auto &next = theme.loadAction(*theme.inputPanel->next);
        if (prev.valid() && next.valid()) {
            cairo_save(cr);
            int prevY = 0, nextY = 0;
            switch (*theme.inputPanel->buttonAlignment) {
            case PageButtonAlignment::Top:
                prevY = *margin.marginTop;
                nextY = *margin.marginTop;
                break;
            case PageButtonAlignment::FirstCandidate:
                prevY =
                    candidateRegions_.front().top() +
                    (candidateRegions_.front().height() - prev.height()) / 2.0;
                ;
                nextY =
                    candidateRegions_.front().top() +
                    (candidateRegions_.front().height() - prev.height()) / 2.0;
                ;
                break;
            case PageButtonAlignment::Center:
                prevY =
                    *margin.marginTop + (height - *margin.marginTop -
                                         *margin.marginBottom - prev.height()) /
                                            2.0;
                nextY =
                    *margin.marginTop + (height - *margin.marginTop -
                                         *margin.marginBottom - next.height()) /
                                            2.0;
                break;
            case PageButtonAlignment::LastCandidate:
                prevY =
                    candidateRegions_.back().top() +
                    (candidateRegions_.back().height() - prev.height()) / 2.0;
                nextY =
                    candidateRegions_.back().top() +
                    (candidateRegions_.back().height() - next.height()) / 2.0;
                break;
            case PageButtonAlignment::Bottom:
            default:
                prevY = height - *margin.marginBottom - prev.height();
                nextY = height - *margin.marginBottom - next.height();
                break;
            }
            nextRegion_.setPosition(width - *margin.marginRight - next.width(),
                                    nextY);
            nextRegion_.setSize(next.width(), next.height());
            cairo_translate(cr, nextRegion_.left(), nextRegion_.top());
            shrink(nextRegion_, *theme.inputPanel->next->clickMargin);
            double alpha = 1.0;
            if (!hasNext_) {
                alpha = 0.3;
            } else if (nextHovered_) {
                alpha = 0.7;
            }
            theme.paint(cr, *theme.inputPanel->next, alpha);
            cairo_restore(cr);
            cairo_save(cr);
            prevRegion_.setPosition(width - *margin.marginRight - next.width() -
                                        prev.width(),
                                    prevY);
            prevRegion_.setSize(prev.width(), prev.height());
            cairo_translate(cr, prevRegion_.left(), prevRegion_.top());
            shrink(prevRegion_, *theme.inputPanel->prev->clickMargin);
            alpha = 1.0;
            if (!hasPrev_) {
                alpha = 0.3;
            } else if (prevHovered_) {
                alpha = 0.7;
            }
            theme.paint(cr, *theme.inputPanel->prev, alpha);
            cairo_restore(cr);
        }
    }
}

void InputWindow::click(int x, int y) {
    auto *inputContext = inputContext_.get();
    if (!inputContext) {
        return;
    }
    const auto candidateList = inputContext->inputPanel().candidateList();
    if (!candidateList) {
        return;
    }
    if (expandable_ && !expandRegion_.isEmpty() &&
        expandRegion_.contains(x, y)) {
        if (expanded_) {
            collapseGrid();
        } else {
            expandGrid(inputContext);
        }
        inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
        return;
    }
    if (expanded_) {
        for (size_t idx = 0, e = candidateRegions_.size(); idx < e; idx++) {
            if (candidateRegions_[idx].contains(x, y)) {
                selectGridWord(inputContext, gridTop_ * kGridColumns + idx);
                return;
            }
        }
        return;
    }
    if (auto *pageable = candidateList->toPageable()) {
        if (pageable->hasPrev() && prevRegion_.contains(x, y)) {
            pageable->prev();
            inputContext->updateUserInterface(
                UserInterfaceComponent::InputPanel);
            return;
        }
        if (pageable->hasNext() && nextRegion_.contains(x, y)) {
            pageable->next();
            inputContext->updateUserInterface(
                UserInterfaceComponent::InputPanel);
            return;
        }
    }
    for (size_t idx = 0, e = candidateRegions_.size(); idx < e; idx++) {
        if (candidateRegions_[idx].contains(x, y)) {
            const auto *candidate =
                nthCandidateIgnorePlaceholder(*candidateList, idx);
            if (candidate) {
                candidate->select(inputContext);
            }
            break;
        }
    }
}

void InputWindow::wheel(bool up) {
    if (!*parent_->config().useWheelForPaging) {
        return;
    }
    auto *inputContext = inputContext_.get();
    if (!inputContext) {
        return;
    }
    const auto candidateList = inputContext->inputPanel().candidateList();
    if (!candidateList) {
        return;
    }
    if (expanded_) {
        moveGridCursor(inputContext,
                       gridCursor_ + (up ? -kGridColumns : kGridColumns));
        return;
    }
    if (auto *pageable = candidateList->toPageable()) {
        if (up) {
            if (pageable->hasPrev()) {
                pageable->prev();
                inputContext->updateUserInterface(
                    UserInterfaceComponent::InputPanel);
            }
        } else {
            if (pageable->hasNext()) {
                pageable->next();
                inputContext->updateUserInterface(
                    UserInterfaceComponent::InputPanel);
            }
        }
    }
}

void InputWindow::setFontDPI(int dpi) {
    if (dpi != lastFontDPI_) {
        lastFontDPI_ = dpi;
        gridCellW_ = 0;
        gridLabelW_ = 0;
    }
    // Unlike pango cairo context, Cairo font map does not accept negative dpi.
    // Restore to default value instead.
    if (dpi <= 0) {
        pango_cairo_font_map_set_resolution(
            PANGO_CAIRO_FONT_MAP(fontMap_.get()), fontMapDefaultDPI_);
    } else {
        pango_cairo_font_map_set_resolution(
            PANGO_CAIRO_FONT_MAP(fontMap_.get()), dpi);
    }
    pango_cairo_context_set_resolution(context_.get(), dpi);
}

int InputWindow::highlight() const {
    // In the grid the highlight always marks what Space will select.
    if (expanded_) {
        return candidateIndex_;
    }
    int highlightIndex = (hoverIndex_ >= 0) ? hoverIndex_ : candidateIndex_;
    return highlightIndex;
}

bool InputWindow::hover(int x, int y) {
    bool needRepaint = false;

    bool prevHovered = false;
    bool nextHovered = false;
    auto oldHighlight = highlight();
    auto oldHover = hoverIndex_;
    hoverIndex_ = -1;

    bool expandHovered = expandable_ && !expandRegion_.isEmpty() &&
                         expandRegion_.contains(x, y);
    needRepaint = expandHovered_ != expandHovered;
    expandHovered_ = expandHovered;

    prevHovered = prevRegion_.contains(x, y);
    if (!prevHovered) {
        nextHovered = nextRegion_.contains(x, y);
        if (!nextHovered) {
            for (int idx = 0, e = candidateRegions_.size(); idx < e; idx++) {
                if (candidateRegions_[idx].contains(x, y)) {
                    hoverIndex_ = idx;
                    break;
                }
            }
        }
    }

    needRepaint = needRepaint || prevHovered_ != prevHovered;
    prevHovered_ = prevHovered;

    needRepaint = needRepaint || nextHovered_ != nextHovered;
    nextHovered_ = nextHovered;

    needRepaint = needRepaint || oldHighlight != highlight() ||
                  oldHover != hoverIndex_;
    return needRepaint;
}

std::string InputWindow::gridKeyFor(InputContext *inputContext) {
    auto *rime = rimeFor(parent_->instance(), inputContext);
    auto key = callRime<IRimeEngine::compositionKey>(rime, std::string(),
                                                     inputContext);
    if (key.empty()) {
        return {};
    }
    return std::to_string(reinterpret_cast<uintptr_t>(inputContext)) + '\x1f' +
           key;
}

int InputWindow::engineCursor(InputContext *inputContext) {
    auto *rime = rimeFor(parent_->instance(), inputContext);
    return callRime<IRimeEngine::globalCursor>(rime, -1, inputContext);
}

bool InputWindow::syncCursor(InputContext *inputContext, int index) {
    auto *rime = rimeFor(parent_->instance(), inputContext);
    return callRime<IRimeEngine::highlightCandidate>(rime, false,
                                                     inputContext, index);
}

void InputWindow::collapseGrid() {
    expanded_ = false;
    gridKey_.clear();
    gridWords_.clear();
    gridEnd_ = false;
    gridCursor_ = gridTop_ = 0;
    gridCellW_ = gridLabelW_ = 0;
    hoverIndex_ = -1;
}

void InputWindow::ensureGridWords(InputContext *inputContext, int count) {
    auto list = inputContext->inputPanel().candidateList();
    auto *bulk = list ? list->toBulk() : nullptr;
    if (!bulk) {
        gridEnd_ = true;
        return;
    }
    count = std::min(count, kGridLimit);
    while (!gridEnd_ && static_cast<int>(gridWords_.size()) < count) {
        try {
            const auto &word = bulk->candidateFromAll(gridWords_.size());
            gridWords_.push_back(
                parent_->instance()->outputFilter(inputContext, word.text()));
        } catch (const std::exception &) {
            gridEnd_ = true;
        }
    }
    if (static_cast<int>(gridWords_.size()) >= kGridLimit) {
        gridEnd_ = true;
    }
}

bool InputWindow::expandGrid(InputContext *inputContext) {
    auto key = gridKeyFor(inputContext);
    int cursor = engineCursor(inputContext);
    if (key.empty() || cursor < 0 || cursor >= kGridLimit) {
        return false;
    }
    collapseGrid();
    int row = cursor / kGridColumns;
    ensureGridWords(inputContext, (row + kGridRows) * kGridColumns);
    if (cursor >= static_cast<int>(gridWords_.size())) {
        collapseGrid();
        return false;
    }
    expanded_ = true;
    gridKey_ = std::move(key);
    gridCursor_ = cursor;
    // Start at the current row, keeping earlier rows reachable above.
    gridTop_ = row;
    int totalRows = (gridWords_.size() + kGridColumns - 1) / kGridColumns;
    gridTop_ = std::clamp(gridTop_, 0, std::max(0, totalRows - kGridRows));
    return true;
}

void InputWindow::fillGrid(InputContext *inputContext) {
    ensureGridWords(inputContext, (gridTop_ + kGridRows) * kGridColumns);
    int begin = gridTop_ * kGridColumns;
    int count = std::min(kGridColumns * kGridRows,
                         static_cast<int>(gridWords_.size()) - begin);
    resizeCandidates(std::max(count, 0));
    for (int i = 0; i < count; i++) {
        int index = begin + i;
        Text label(std::to_string(i % kGridColumns + 1) + " ");
        setTextToMultilineLayout(inputContext, labelLayouts_[i], label);
        setTextToMultilineLayout(inputContext, candidateLayouts_[i],
                                 gridWords_[index]);
        if (candidateLayouts_[i].lines_.size() > 1) {
            candidateLayouts_[i].lines_.resize(1);
            candidateLayouts_[i].attrLists_.resize(1);
            candidateLayouts_[i].highlightAttrLists_.resize(1);
        }
    }
    candidateIndex_ = gridCursor_ - begin;
}

void InputWindow::moveGridCursor(InputContext *inputContext, int cursor) {
    cursor = std::max(cursor, 0);
    ensureGridWords(inputContext,
                    (cursor / kGridColumns + kGridRows) * kGridColumns);
    int last = static_cast<int>(gridWords_.size()) - 1;
    if (last < 0) {
        collapseGrid();
        inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
        return;
    }
    if (cursor > last) {
        // Moving down into a partial last row lands on its last word.
        if (cursor / kGridColumns > last / kGridColumns &&
            gridCursor_ / kGridColumns == last / kGridColumns) {
            return;
        }
        cursor = last;
    }
    gridCursor_ = cursor;
    int row = gridCursor_ / kGridColumns;
    if (row < gridTop_) {
        gridTop_ = row;
    } else if (row >= gridTop_ + kGridRows) {
        gridTop_ = row - kGridRows + 1;
    }
    hoverIndex_ = -1;
    syncCursor(inputContext, gridCursor_);
    inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
}

void InputWindow::selectGridWord(InputContext *inputContext, int index) {
    auto list = inputContext->inputPanel().candidateList();
    auto *bulk = list ? list->toBulk() : nullptr;
    if (!bulk || index < 0 || index >= static_cast<int>(gridWords_.size())) {
        return;
    }
    collapseGrid();
    try {
        bulk->candidateFromAll(index).select(inputContext);
    } catch (const std::exception &) {
    }
    inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
}

bool InputWindow::moveBarCursor(InputContext *inputContext, int delta) {
    auto list = inputContext->inputPanel().candidateList();
    if (!list || !list->toBulk() || *parent_->config().verticalCandidateList ||
        list->layoutHint() == CandidateLayoutHint::Vertical) {
        return false;
    }
    int cursor = engineCursor(inputContext);
    if (cursor < 0) {
        return false;
    }
    bool moved = false;
    int next = cursor + delta;
    if (next >= 0) {
        try {
            list->toBulk()->candidateFromAll(next);
            moved = syncCursor(inputContext, next);
        } catch (const std::exception &) {
        }
    }
    if (moved || hoverIndex_ != -1) {
        hoverIndex_ = -1;
        inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
    }
    return true;
}

bool InputWindow::keyEvent(KeyEvent &event) {
    auto *inputContext = event.inputContext();
    auto key = event.key();
    if (event.isRelease()) {
        return consumedKeys_.erase(event.rawKey().sym()) > 0;
    }
    consumedKeys_.erase(event.rawKey().sym());
    if (!visible_ || inputContext_.get() != inputContext) {
        return false;
    }
    auto consume = [&]() {
        consumedKeys_.insert(event.rawKey().sym());
        return true;
    };
    auto refresh = [&]() {
        inputContext->updateUserInterface(UserInterfaceComponent::InputPanel);
    };

    if (!expanded_) {
        if (expandable_ && key.check(FcitxKey_Down) &&
            expandGrid(inputContext)) {
            refresh();
            return consume();
        }
        if ((key.check(FcitxKey_Right) || key.check(FcitxKey_Left)) &&
            moveBarCursor(inputContext, key.check(FcitxKey_Right) ? 1 : -1)) {
            return consume();
        }
        return false;
    }
    if (gridKey_ != gridKeyFor(inputContext)) {
        collapseGrid();
        return false;
    }

    int row = gridCursor_ / kGridColumns;
    if (key.check(FcitxKey_Down)) {
        moveGridCursor(inputContext, gridCursor_ + kGridColumns);
    } else if (key.check(FcitxKey_Up)) {
        if (row == 0) {
            collapseGrid();
            refresh();
        } else {
            moveGridCursor(inputContext, gridCursor_ - kGridColumns);
        }
    } else if (key.check(FcitxKey_Left)) {
        moveGridCursor(inputContext, gridCursor_ - 1);
    } else if (key.check(FcitxKey_Right)) {
        moveGridCursor(inputContext, gridCursor_ + 1);
    } else if (key.check(FcitxKey_Next) || key.check(FcitxKey_equal)) {
        moveGridCursor(inputContext, gridCursor_ + kGridColumns * kGridRows);
    } else if (key.check(FcitxKey_Prior) || key.check(FcitxKey_minus)) {
        moveGridCursor(inputContext, gridCursor_ - kGridColumns * kGridRows);
    } else if (key.check(FcitxKey_Escape)) {
        collapseGrid();
        refresh();
    } else if (key.check(FcitxKey_space)) {
        selectGridWord(inputContext, gridCursor_);
    } else if (int digit = key.digitSelection(); digit >= 0) {
        int index = row * kGridColumns + digit;
        if (digit < kGridColumns &&
            index < static_cast<int>(gridWords_.size())) {
            selectGridWord(inputContext, index);
        }
    } else {
        if (!key.isModifier()) {
            // Rime already highlights gridCursor_, so punctuation and other
            // shortcuts act on the selected candidate.
            collapseGrid();
            refresh();
        }
        return false;
    }
    return consume();
}

void InputWindow::paintExpandButton(cairo_t *cr, int x, int y, int size) {
    auto &theme = parent_->theme();
    cairo_save(cr);
    double cx = x + size / 2.0, cy = y + size / 2.0;
    if (expandHovered_) {
        Color hover = theme.inputPanelText();
        hover.setAlphaF(0.10);
        cairoSetSourceColor(cr, hover);
        cairo_arc(cr, cx, cy, size / 2.0 - 2, 0, 2 * M_PI);
        cairo_fill(cr);
    }
    Color color = theme.inputPanelText();
    color.setAlphaF(0.55);
    cairoSetSourceColor(cr, color);
    cairo_set_line_width(cr, std::max(1.5, size / 14.0));
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    double w = size * 0.2, h = size * 0.1 * (expanded_ ? -1 : 1);
    cairo_move_to(cr, cx - w, cy - h);
    cairo_line_to(cr, cx, cy + h);
    cairo_line_to(cr, cx + w, cy - h);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void InputWindow::paintGrid(cairo_t *cr, int top, int fontHeight,
                            double scale) {
    auto &theme = parent_->theme();
    const auto &margin = *theme.inputPanel->contentMargin;
    const auto &textMargin = *theme.inputPanel->textMargin;
    const auto &highlightMargin = *theme.inputPanel->highlight->margin;
    int activeRow = gridCursor_ / kGridColumns;
    int highlightIndex = highlight();
    int rows = (nCandidates_ + kGridColumns - 1) / kGridColumns;

    // Subtle band behind the row that number keys select from.
    int bandRow = activeRow - gridTop_;
    if (bandRow >= 0 && bandRow < rows) {
        cairo_save(cr);
        Color band = theme.inputPanelHighlightCandidateBackground();
        band.setAlphaF(0.08);
        cairoSetSourceColor(cr, band);
        cairo_rectangle(cr, 0, top + bandRow * gridCellH_ + 2,
                        gridCellW_ * kGridColumns, gridCellH_ - 4);
        cairo_fill(cr);
        cairo_restore(cr);
    }

    for (size_t i = 0; i < nCandidates_; i++) {
        int col = i % kGridColumns, row = i / kGridColumns;
        int cellX = col * gridCellW_, cellY = top + row * gridCellH_;
        int x = cellX + *textMargin.marginLeft;
        int y = cellY + *textMargin.marginTop;
        bool hl = static_cast<int>(i) == highlightIndex;
        if (!hl && static_cast<int>(i) == hoverIndex_) {
            cairo_save(cr);
            Color hover = theme.inputPanelHighlightCandidateBackground();
            hover.setAlphaF(0.15);
            cairoSetSourceColor(cr, hover);
            cairo_rectangle(cr, cellX + 2, cellY + 2, gridCellW_ - 4,
                            gridCellH_ - 4);
            cairo_fill(cr);
            cairo_restore(cr);
        }
        if (hl) {
            cairo_save(cr);
            cairo_translate(cr, x - *highlightMargin.marginLeft,
                            y - *highlightMargin.marginTop);
            theme.paint(cr, *theme.inputPanel->highlight,
                        gridCellW_ - *textMargin.marginLeft -
                            *textMargin.marginRight +
                            *highlightMargin.marginLeft +
                            *highlightMargin.marginRight,
                        fontHeight + *highlightMargin.marginTop +
                            *highlightMargin.marginBottom,
                        /*alpha=*/1.0, scale);
            cairo_restore(cr);
        }
        if (gridTop_ + row == activeRow || hl) {
            labelLayouts_[i].render(cr, x, y, fontHeight, hl);
        }
        candidateLayouts_[i].render(cr, x + gridLabelW_, y, fontHeight, hl);

        Rect region;
        region.setPosition(*margin.marginLeft + cellX,
                           *margin.marginTop + cellY);
        region.setSize(gridCellW_, gridCellH_);
        candidateRegions_.push_back(region);
    }
}

} // namespace fcitx::classicui
