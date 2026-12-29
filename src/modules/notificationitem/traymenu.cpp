/*
 * SPDX-FileCopyrightText: 2026
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "traymenu.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "fcitx/action.h"
#include "fcitx/inputmethodentry.h"
#include "fcitx/inputmethodmanager.h"
#include "fcitx/menu.h"
#include "fcitx/userinterfacemanager.h"
#include "dbusmenu.h"
#include "notificationitem.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XInput2.h>
#include <X11/keysym.h>
#include <cairo/cairo-xlib.h>
#include <pango/pangocairo.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>

#ifdef None
#undef None
#endif

namespace fcitx {
namespace {

constexpr int kShadow = 14;
constexpr int kRadius = 10;
constexpr int kItemH = 36;
constexpr int kHeaderH = 54;
constexpr int kSepH = 9;
constexpr int kPadX = 14;
constexpr int kMinW = 208;
constexpr int kArrowW = 16;
constexpr int kCheckIndent = 18;
constexpr int kScreenMargin = 8;

void setSource(cairo_t *cr, double r, double g, double b, double a = 1.0) {
    cairo_set_source_rgba(cr, r / 255.0, g / 255.0, b / 255.0, a);
}

} // namespace

TrayMenu::TrayMenu(NotificationItem *parent) : parent_(parent) {}

TrayMenu::~TrayMenu() {
    hide();
    activateTimer_.reset();
    closeDisplay();
    if (context_) {
        g_object_unref(context_);
        context_ = nullptr;
    }
}

int TrayMenu::scaled(double v) const {
    return static_cast<int>(std::lround(v * scale_));
}

int TrayMenu::shadowSize() const { return depth_ == 32 ? scaled(kShadow) : 0; }

void TrayMenu::closeDisplay() {
    ioEvent_.reset();
    if (dpy_) {
        if (ownColormap_ && colormap_) {
            XFreeColormap(dpy_, colormap_);
        }
        colormap_ = 0;
        ownColormap_ = false;
        XCloseDisplay(dpy_);
        dpy_ = nullptr;
    }
    visual_ = nullptr;
    depth_ = 0;
    xiOpcode_ = -1;
    escapeKey_ = 0;
}

void TrayMenu::updateScale() {
    scale_ = 1.0;
    if (!dpy_) {
        return;
    }
    if (const char *rm = XResourceManagerString(dpy_)) {
        const char *p = rm;
        while (*p) {
            const char *eol = std::strchr(p, '\n');
            size_t len = eol ? static_cast<size_t>(eol - p) : std::strlen(p);
            if (len > 8 && std::strncmp(p, "Xft.dpi:", 8) == 0) {
                const char *val = p + 8;
                char *end = nullptr;
                double dpi = std::strtod(val, &end);
                if (end != val && dpi >= 48.0 && dpi <= 480.0) {
                    scale_ = std::clamp(dpi / 96.0, 1.0, 3.0);
                }
                break;
            }
            if (!eol) {
                break;
            }
            p = eol + 1;
        }
    }
}

bool TrayMenu::available() {
    ensureDisplay();
    return dpy_ != nullptr;
}

void TrayMenu::ensureDisplay() {
    if (dpy_) {
        return;
    }
    dpy_ = XOpenDisplay(nullptr);
    if (!dpy_) {
        return;
    }
    screen_ = DefaultScreen(dpy_);
    XVisualInfo vinfo;
    if (XMatchVisualInfo(dpy_, screen_, 32, TrueColor, &vinfo)) {
        visual_ = reinterpret_cast<X11Visual *>(vinfo.visual);
        depth_ = 32;
        colormap_ = XCreateColormap(dpy_, RootWindow(dpy_, screen_),
                                    reinterpret_cast<Visual *>(visual_),
                                    AllocNone);
        ownColormap_ = true;
    } else {
        visual_ = reinterpret_cast<X11Visual *>(DefaultVisual(dpy_, screen_));
        depth_ = DefaultDepth(dpy_, screen_);
        colormap_ = DefaultColormap(dpy_, screen_);
        ownColormap_ = false;
    }
    updateScale();
    int xiEvent = 0, xiError = 0, major = 2, minor = 2;
    if (XQueryExtension(dpy_, "XInputExtension", &xiOpcode_, &xiEvent,
                        &xiError) &&
        XIQueryVersion(dpy_, &major, &minor) == Success) {
        escapeKey_ = XKeysymToKeycode(dpy_, XK_Escape);
    } else {
        xiOpcode_ = -1;
    }
    if (!context_) {
        fontMap_ = pango_cairo_font_map_get_default();
        context_ = pango_font_map_create_context(fontMap_);
    }
    ioEvent_ = parent_->instance()->eventLoop().addIOEvent(
        ConnectionNumber(dpy_),
        IOEventFlags{IOEventFlag::In, IOEventFlag::Hup, IOEventFlag::Err},
        [this](EventSourceIO *, int, IOEventFlags flags) {
            if (flags.testAny(IOEventFlags{IOEventFlag::Hup,
                                           IOEventFlag::Err})) {
                hide();
                closeDisplay();
                return false;
            }
            while (dpy_ && XPending(dpy_)) {
                XEvent xev;
                XNextEvent(dpy_, &xev);
                handleEvent(xev);
            }
            return true;
        });
}

TrayMenu::MonitorRect TrayMenu::monitorAt(int x, int y) const {
    MonitorRect fallback{0, 0, DisplayWidth(dpy_, screen_),
                         DisplayHeight(dpy_, screen_)};
    int scr = 0;
    xcb_connection_t *conn = xcb_connect(DisplayString(dpy_), &scr);
    if (!conn || xcb_connection_has_error(conn)) {
        if (conn) {
            xcb_disconnect(conn);
        }
        return fallback;
    }
    MonitorRect result = fallback;
    const xcb_setup_t *setup = xcb_get_setup(conn);
    xcb_screen_iterator_t sit = xcb_setup_roots_iterator(setup);
    for (int i = 0; i < scr && sit.rem; ++i) {
        xcb_screen_next(&sit);
    }
    if (sit.rem) {
        const auto *ext = xcb_get_extension_data(conn, &xcb_randr_id);
        if (ext && ext->present) {
            auto cookie = xcb_randr_get_monitors(conn, sit.data->root, 1);
            auto *reply = xcb_randr_get_monitors_reply(conn, cookie, nullptr);
            if (reply) {
                auto it = xcb_randr_get_monitors_monitors_iterator(reply);
                long long bestDist = -1;
                for (; it.rem; xcb_randr_monitor_info_next(&it)) {
                    const auto *m = it.data;
                    if (m->width == 0 || m->height == 0) {
                        continue;
                    }
                    int dx = 0;
                    if (x < m->x) {
                        dx = m->x - x;
                    } else if (x >= m->x + m->width) {
                        dx = x - (m->x + m->width - 1);
                    }
                    int dy = 0;
                    if (y < m->y) {
                        dy = m->y - y;
                    } else if (y >= m->y + m->height) {
                        dy = y - (m->y + m->height - 1);
                    }
                    long long dist =
                        static_cast<long long>(dx) * dx +
                        static_cast<long long>(dy) * dy;
                    if (bestDist < 0 || dist < bestDist) {
                        bestDist = dist;
                        result = MonitorRect{m->x, m->y, m->width, m->height};
                    }
                }
                free(reply);
            }
        }
    }
    xcb_disconnect(conn);
    return result;
}

void TrayMenu::drawRoundRect(cairo_t *cr, double x, double y, double w, double h,
                             double r) {
    if (r <= 0) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI_2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI_2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI_2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI_2);
    cairo_close_path(cr);
}

void TrayMenu::drawText(cairo_t *cr, const std::string &text, double x, double y,
                        double size, bool bold, double r, double g, double b,
                        double boxH, double boxW) {
    auto *layout = pango_layout_new(context_);
    auto *desc = pango_font_description_from_string("Noto Sans CJK SC, Sans");
    pango_font_description_set_absolute_size(desc, size * scale_ * PANGO_SCALE);
    pango_font_description_set_weight(
        desc, bold ? PANGO_WEIGHT_MEDIUM : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, text.c_str(), text.size());
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(layout, &tw, &th);
    double drawX = boxW > 0 ? x + (boxW - tw) / 2.0 : x;
    double drawY = boxH > 0 ? y + (boxH - th) / 2.0 : y;
    setSource(cr, r, g, b);
    cairo_move_to(cr, std::round(drawX), std::round(drawY));
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(desc);
    g_object_unref(layout);
}

std::pair<int, int> TrayMenu::textSize(const std::string &text, double size,
                                       bool bold) {
    auto *layout = pango_layout_new(context_);
    auto *desc = pango_font_description_from_string("Noto Sans CJK SC, Sans");
    pango_font_description_set_absolute_size(desc, size * scale_ * PANGO_SCALE);
    pango_font_description_set_weight(
        desc, bold ? PANGO_WEIGHT_MEDIUM : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, text.c_str(), text.size());
    int w = 0, h = 0;
    pango_layout_get_pixel_size(layout, &w, &h);
    pango_font_description_free(desc);
    g_object_unref(layout);
    return {w, h};
}

void TrayMenu::rebuild() {
    items_.clear();
    ic_.unwatch();
    auto *instance = parent_->instance();
    if (auto *lastIc = parent_->menu()->lastRelevantIc()) {
        ic_ = lastIc->watch();
    }

    auto makeActionCallback = [this](int actionId) {
        return [this, actionId]() {
            if (auto *targetIc = ic_.get()) {
                if (auto *act = parent_->instance()
                                    ->userInterfaceManager()
                                    .lookupActionById(actionId)) {
                    act->activate(targetIc);
                }
            }
        };
    };

    Item header;
    header.type = ItemType::Header;
    header.label = parent_->chineseMode() ? "中文输入" : "英文输入";
    if (auto *currentIc = ic_.get()) {
        if (const auto *entry = instance->inputMethodEntry(currentIc)) {
            header.hint = entry->name();
        }
    }
    items_.push_back(std::move(header));

    Item toggle;
    toggle.label = parent_->chineseMode() ? "切换到英文" : "切换到中文";
    toggle.activate = [this]() { parent_->toggleMode(); };
    items_.push_back(std::move(toggle));

    auto &imManager = instance->inputMethodManager();
    if (imManager.groupCount() > 1) {
        Item group;
        group.label = "分组";
        for (const auto &name : imManager.groups()) {
            Item child;
            child.label = name;
            child.checkable = true;
            child.checked = imManager.currentGroup().name() == name;
            child.activate = [this, name]() {
                parent_->instance()->inputMethodManager().setCurrentGroup(name);
            };
            group.children.push_back(std::move(child));
        }
        items_.push_back(std::move(group));
    }

    if (imManager.currentGroup().inputMethodList().size() > 1) {
        Item sep;
        sep.type = ItemType::Separator;
        items_.push_back(sep);
        auto *currentIc = ic_.get();
        const auto *current =
            currentIc ? instance->inputMethodEntry(currentIc) : nullptr;
        for (const auto &im : imManager.currentGroup().inputMethodList()) {
            const auto *entry = imManager.entry(im.name());
            if (!entry) {
                continue;
            }
            Item item;
            item.label = entry->name();
            item.checkable = true;
            item.checked = current == entry;
            auto unique = entry->uniqueName();
            item.activate = [this, unique]() {
                parent_->instance()->setCurrentInputMethod(
                    ic_.get(), unique, /*local=*/false);
            };
            items_.push_back(std::move(item));
        }
    }

    std::vector<Item> subMenus;
    Item options;
    options.label = "输入选项";
    if (auto *currentIc = ic_.get()) {
        const bool isRime = instance->inputMethod(currentIc) == "rime";
        bool renamedSchema = false;
        for (auto *action : currentIc->statusArea().allActions()) {
            if (!action->id() || action->isSeparator()) {
                continue;
            }
            if (auto *menu = action->menu()) {
                Item sub;
                sub.label = action->shortText(currentIc);
                for (auto *menuAction : menu->actions()) {
                    if (!menuAction->id() || menuAction->isSeparator()) {
                        continue;
                    }
                    Item child;
                    child.label = menuAction->shortText(currentIc);
                    child.checkable = menuAction->isCheckable();
                    child.checked = child.checkable &&
                                    menuAction->isChecked(currentIc);
                    child.activate = makeActionCallback(menuAction->id());
                    sub.children.push_back(std::move(child));
                }
                if (!sub.children.empty()) {
                    if (isRime && !renamedSchema) {
                        sub.label = "输入方案";
                        renamedSchema = true;
                    }
                    subMenus.push_back(std::move(sub));
                    continue;
                }
            }
            Item item;
            item.label = action->shortText(currentIc);
            item.checkable = action->isCheckable();
            item.checked = item.checkable && action->isChecked(currentIc);
            item.activate = makeActionCallback(action->id());
            options.children.push_back(std::move(item));
        }
    }
    if (!subMenus.empty() || !options.children.empty()) {
        Item sep;
        sep.type = ItemType::Separator;
        items_.push_back(sep);
    }
    for (auto &sub : subMenus) {
        items_.push_back(std::move(sub));
    }
    if (!options.children.empty()) {
        items_.push_back(std::move(options));
    }

    Item sep;
    sep.type = ItemType::Separator;
    items_.push_back(sep);

    Item settings;
    settings.label = "设置";
    settings.activate = [this]() { parent_->instance()->configure(); };
    items_.push_back(std::move(settings));

    Item exit;
    exit.label = "退出";
    exit.activate = [this]() { parent_->instance()->exit(); };
    items_.push_back(std::move(exit));
}

void TrayMenu::layout(Popup &popup, std::vector<Item> &items, bool header) {
    const int shadow = shadowSize();
    const int padX = scaled(kPadX);
    const int padY = scaled(8);
    const int checkIndent = scaled(kCheckIndent);
    const int arrowW = scaled(kArrowW);

    bool hasCheck = false;
    for (const auto &item : items) {
        if (item.type == ItemType::Entry && (item.checkable || item.checked)) {
            hasCheck = true;
            break;
        }
    }
    popup.hasCheck = hasCheck;

    int contentW = scaled(kMinW);
    int contentH = padY;
    for (auto &item : items) {
        item.y = contentH;
        if (item.type == ItemType::Header && header) {
            item.h = scaled(kHeaderH);
            int labelW = textSize(item.label, 14, true).first;
            int hintW = item.hint.empty()
                            ? 0
                            : textSize(item.hint, 11.5, false).first;
            int headerW = padX + scaled(38) + std::max(labelW, hintW) + padX;
            contentW = std::max(contentW, headerW);
        } else if (item.type == ItemType::Separator) {
            item.h = scaled(kSepH);
        } else {
            item.h = scaled(kItemH);
            int w = padX * 2 + textSize(item.label, 13.5, false).first +
                    (hasCheck ? checkIndent : 0) + scaled(12);
            if (!item.children.empty()) {
                w += arrowW;
            }
            contentW = std::max(contentW, w);
        }
        contentH += item.h;
    }
    contentH += padY;
    popup.w = contentW + shadow * 2;
    popup.h = contentH + shadow * 2;
    popup.items = &items;
}

void TrayMenu::createPopup(Popup &popup) {
    destroyPopup(popup);
    XSetWindowAttributes attrs;
    attrs.colormap = colormap_;
    attrs.border_pixel = 0;
    attrs.background_pixel = 0;
    attrs.override_redirect = True;
    attrs.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask |
                       PointerMotionMask | LeaveWindowMask | KeyPressMask;
    popup.window = XCreateWindow(
        dpy_, RootWindow(dpy_, screen_), popup.x, popup.y, popup.w, popup.h, 0,
        depth_, InputOutput, reinterpret_cast<Visual *>(visual_),
        CWColormap | CWBorderPixel | CWBackPixel | CWOverrideRedirect |
            CWEventMask,
        &attrs);
    popup.surface = cairo_xlib_surface_create(
        dpy_, popup.window, reinterpret_cast<Visual *>(visual_), popup.w,
        popup.h);
    popup.cr = cairo_create(popup.surface);
    // Keep the popup from stealing keyboard focus from the current app.
    XWMHints hints;
    hints.flags = InputHint;
    hints.input = False;
    XSetWMHints(dpy_, popup.window, &hints);
    XMapRaised(dpy_, popup.window);
}

void TrayMenu::destroyPopup(Popup &popup) {
    if (popup.cr) {
        cairo_destroy(popup.cr);
        popup.cr = nullptr;
    }
    if (popup.surface) {
        cairo_surface_destroy(popup.surface);
        popup.surface = nullptr;
    }
    if (popup.window) {
        XDestroyWindow(dpy_, popup.window);
        popup.window = 0;
    }
    popup.hover = -1;
}

void TrayMenu::paint(Popup &popup, bool header) {
    if (!popup.cr || !popup.items) {
        return;
    }
    const int shadow = shadowSize();
    const double radius = depth_ == 32 ? scaled(kRadius) : 0.0;
    const int padX = scaled(kPadX);
    const int checkIndent = popup.hasCheck ? scaled(kCheckIndent) : 0;

    auto *cr = popup.cr;
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    if (depth_ == 32) {
        cairo_set_source_rgba(cr, 0, 0, 0, 0);
    } else {
        setSource(cr, 255, 255, 255);
    }
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    if (depth_ == 32) {
        // Soft shadow, WeChat-style floating card.
        for (int i = 8; i >= 1; --i) {
            const double off = i * scale_;
            setSource(cr, 0, 0, 0, 0.035);
            drawRoundRect(cr, shadow - off, shadow - off + scale_,
                          popup.w - shadow * 2 + off * 2,
                          popup.h - shadow * 2 + off * 2, radius + off);
            cairo_fill(cr);
        }
    }

    setSource(cr, 255, 255, 255);
    drawRoundRect(cr, shadow, shadow, popup.w - shadow * 2,
                  popup.h - shadow * 2, radius);
    cairo_fill_preserve(cr);
    setSource(cr, 230, 230, 230);
    cairo_set_line_width(cr, std::max(1.0, scale_));
    cairo_stroke(cr);

    const int contentW = popup.w - shadow * 2;
    for (size_t i = 0; i < popup.items->size(); ++i) {
        auto &item = (*popup.items)[i];
        const int y = shadow + item.y;
        if (item.type == ItemType::Separator) {
            setSource(cr, 238, 238, 238);
            cairo_rectangle(cr, shadow + scaled(12), y + item.h / 2,
                            contentW - scaled(24), std::max(1, scaled(1)));
            cairo_fill(cr);
            continue;
        }
        if (item.type == ItemType::Header && header) {
            const bool chinese = parent_->chineseMode();
            const double badge = scaled(28);
            const double bx = shadow + padX;
            const double by = y + (item.h - badge) / 2.0;
            setSource(cr, chinese ? 7 : 142, chinese ? 193 : 142,
                      chinese ? 96 : 147);
            drawRoundRect(cr, bx, by, badge, badge, scaled(7));
            cairo_fill(cr);
            drawText(cr, chinese ? "中" : "英", bx, by, 13, true, 255, 255, 255,
                     badge, badge);
            const double tx = bx + badge + scaled(10);
            if (!item.hint.empty()) {
                drawText(cr, item.label, tx, y + scaled(6), 14, true, 25, 25,
                         25, scaled(22));
                drawText(cr, item.hint, tx, y + scaled(28), 11.5, false, 140,
                         140, 140, scaled(18));
            } else {
                drawText(cr, item.label, tx, y, 14, true, 25, 25, 25, item.h);
            }
            continue;
        }

        const bool hovered = static_cast<int>(i) == popup.hover;
        if (hovered) {
            setSource(cr, 242, 242, 242);
            drawRoundRect(cr, shadow + scaled(6), y + scaled(2),
                          contentW - scaled(12), item.h - scaled(4), scaled(6));
            cairo_fill(cr);
        }
        if (item.checked) {
            drawText(cr, "✓", shadow + padX, y, 13, true, 7, 193, 96, item.h);
        }
        drawText(cr, item.label, shadow + padX + checkIndent, y, 13.5, false,
                 25, 25, 25, item.h);
        if (!item.children.empty()) {
            drawText(cr, "›", shadow + contentW - scaled(22), y, 16, false, 160,
                     160, 160, item.h);
        }
    }
    cairo_surface_flush(popup.surface);
    XFlush(dpy_);
}

int TrayMenu::hitTest(Popup &popup, int x, int y) const {
    if (!popup.items) {
        return -1;
    }
    const int shadow = shadowSize();
    const int lx = x - shadow;
    const int ly = y - shadow;
    if (lx < 0 || ly < 0 || lx > popup.w - shadow * 2 ||
        ly > popup.h - shadow * 2) {
        return -1;
    }
    for (size_t i = 0; i < popup.items->size(); ++i) {
        const auto &item = (*popup.items)[i];
        if (ly >= item.y && ly < item.y + item.h) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void TrayMenu::activateItem(Item &item) {
    if (!item.enabled || item.type != ItemType::Entry) {
        return;
    }
    if (!item.children.empty()) {
        return;
    }
    auto callback = item.activate;
    hide();
    if (!callback) {
        return;
    }
    activateTimer_ = parent_->instance()->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 30000, 0,
        [this, callback](EventSourceTime *, uint64_t) {
            activateTimer_.reset();
            callback();
            return true;
        });
}

void TrayMenu::showSubmenu(int index) {
    if (index < 0 || index >= static_cast<int>(items_.size()) ||
        items_[index].children.empty()) {
        hideSubmenu();
        return;
    }
    if (openSubIndex_ == index && sub_.window) {
        return;
    }
    hideSubmenu();
    openSubIndex_ = index;
    subItems_ = items_[index].children;
    layout(sub_, subItems_, false);

    const int shadow = shadowSize();
    const int margin = scaled(kScreenMargin);
    const auto mon = monitorAt(main_.x + main_.w / 2, main_.y + main_.h / 2);
    sub_.x = main_.x + main_.w - shadow - scaled(6);
    sub_.y = main_.y + items_[index].y;
    if (sub_.x + sub_.w > mon.x + mon.w - margin) {
        sub_.x = main_.x - sub_.w + shadow + scaled(6);
    }
    sub_.x = std::clamp(sub_.x, mon.x + margin,
                        std::max(mon.x + margin, mon.x + mon.w - sub_.w - margin));
    sub_.y = std::clamp(sub_.y, mon.y + margin,
                        std::max(mon.y + margin, mon.y + mon.h - sub_.h - margin));
    createPopup(sub_);
    paint(sub_, false);
}

void TrayMenu::hideSubmenu() {
    destroyPopup(sub_);
    openSubIndex_ = -1;
    subItems_.clear();
}

void TrayMenu::show(int x, int y) {
    ensureDisplay();
    if (!dpy_) {
        return;
    }
    hide();
    updateScale();
    rebuild();
    layout(main_, items_, true);

    const int shadow = shadowSize();
    const int margin = scaled(kScreenMargin);
    const int gap = scaled(4);
    const auto mon = monitorAt(x, y);

    main_.x = x - shadow;
    main_.y = y + gap - shadow;
    if (main_.y + main_.h > mon.y + mon.h - margin) {
        main_.y = y - gap - (main_.h - shadow);
    }
    main_.x = std::clamp(main_.x, mon.x + margin,
                         std::max(mon.x + margin, mon.x + mon.w - main_.w - margin));
    main_.y = std::clamp(main_.y, mon.y + margin,
                         std::max(mon.y + margin, mon.y + mon.h - main_.h - margin));

    createPopup(main_);
    // Do not grab pointer or keyboard. A leftover grab blocks clicking and
    // typing on every workspace, especially after switching desktops.
    // Drop input events queued before this menu was shown.
    XSync(dpy_, False);
    while (XPending(dpy_)) {
        XEvent xev;
        XNextEvent(dpy_, &xev);
    }
    paint(main_, true);
    visible_ = true;
    watchOutsideInput(true);
}

void TrayMenu::watchOutsideInput(bool enable) {
    if (!dpy_ || xiOpcode_ < 0) {
        return;
    }
    // Passively observe input elsewhere; nothing is grabbed.
    unsigned char bits[XIMaskLen(XI_LASTEVENT)] = {};
    XIEventMask mask;
    mask.deviceid = XIAllMasterDevices;
    mask.mask_len = sizeof(bits);
    mask.mask = bits;
    if (enable) {
        XISetMask(bits, XI_RawButtonPress);
        XISetMask(bits, XI_RawKeyPress);
    }
    XISelectEvents(dpy_, RootWindow(dpy_, screen_), &mask, 1);
    XFlush(dpy_);
}

void TrayMenu::handleOutsideInput(XEvent &event) {
    auto *cookie = &event.xcookie;
    if (xiOpcode_ < 0 || cookie->extension != xiOpcode_ ||
        !XGetEventData(dpy_, cookie)) {
        return;
    }
    auto *raw = static_cast<XIRawEvent *>(cookie->data);
    bool dismiss = false;
    if (cookie->evtype == XI_RawKeyPress) {
        dismiss = escapeKey_ && raw->detail == escapeKey_;
    } else if (cookie->evtype == XI_RawButtonPress && raw->detail >= 1 &&
               raw->detail <= 3) {
        Window rootRet = 0, childRet = 0;
        int rootX = 0, rootY = 0, winX = 0, winY = 0;
        unsigned int mask = 0;
        XQueryPointer(dpy_, RootWindow(dpy_, screen_), &rootRet, &childRet,
                      &rootX, &rootY, &winX, &winY, &mask);
        const bool inMain = rootX >= main_.x && rootX < main_.x + main_.w &&
                            rootY >= main_.y && rootY < main_.y + main_.h;
        const bool inSub = sub_.window && rootX >= sub_.x &&
                           rootX < sub_.x + sub_.w && rootY >= sub_.y &&
                           rootY < sub_.y + sub_.h;
        dismiss = !inMain && !inSub;
    }
    XFreeEventData(dpy_, cookie);
    if (dismiss) {
        hide();
    }
}

void TrayMenu::hide() {
    if (!dpy_) {
        visible_ = false;
        return;
    }
    if (visible_) {
        watchOutsideInput(false);
    }
    hideSubmenu();
    destroyPopup(main_);
    visible_ = false;
    main_.hover = -1;
}

void TrayMenu::handleEvent(XEvent &event) {
    if (!visible_) {
        return;
    }
    switch (event.type) {
    case GenericEvent:
        handleOutsideInput(event);
        break;
    case Expose:
        if (event.xexpose.window == main_.window) {
            paint(main_, true);
        } else if (event.xexpose.window == sub_.window) {
            paint(sub_, false);
        }
        break;
    case MotionNotify: {
        int x = event.xmotion.x_root;
        int y = event.xmotion.y_root;
        if (sub_.window && x >= sub_.x && x < sub_.x + sub_.w && y >= sub_.y &&
            y < sub_.y + sub_.h) {
            int hover = hitTest(sub_, x - sub_.x, y - sub_.y);
            if (hover != sub_.hover) {
                sub_.hover = hover;
                paint(sub_, false);
            }
            break;
        }
        int hover = -1;
        if (x >= main_.x && x < main_.x + main_.w && y >= main_.y &&
            y < main_.y + main_.h) {
            hover = hitTest(main_, x - main_.x, y - main_.y);
        }
        if (sub_.window && sub_.hover != -1) {
            sub_.hover = -1;
            paint(sub_, false);
        }
        if (hover != main_.hover) {
            main_.hover = hover;
            paint(main_, true);
        }
        if (hover >= 0 && items_[hover].type == ItemType::Entry) {
            if (!items_[hover].children.empty()) {
                showSubmenu(hover);
            } else {
                hideSubmenu();
            }
        }
        break;
    }
    case ButtonPress: {
        int x = event.xbutton.x_root;
        int y = event.xbutton.y_root;
        const bool inMain = x >= main_.x && x < main_.x + main_.w &&
                            y >= main_.y && y < main_.y + main_.h;
        const bool inSub = sub_.window && x >= sub_.x && x < sub_.x + sub_.w &&
                           y >= sub_.y && y < sub_.y + sub_.h;
        if (!inMain && !inSub) {
            hide();
            break;
        }
        if (inSub) {
            int idx = hitTest(sub_, x - sub_.x, y - sub_.y);
            if (idx >= 0) {
                activateItem(subItems_[idx]);
            }
            break;
        }
        int idx = hitTest(main_, x - main_.x, y - main_.y);
        if (idx >= 0) {
            if (!items_[idx].children.empty()) {
                showSubmenu(idx);
            } else {
                activateItem(items_[idx]);
            }
        }
        break;
    }
    case KeyPress:
        break;
    case LeaveNotify: {
        if (event.xcrossing.window == sub_.window && sub_.hover != -1) {
            sub_.hover = -1;
            paint(sub_, false);
        } else if (event.xcrossing.window == main_.window &&
                   main_.hover != -1 && openSubIndex_ < 0) {
            main_.hover = -1;
            paint(main_, true);
        }
        break;
    }
    default:
        break;
    }
}

} // namespace fcitx
