/*
 * SPDX-FileCopyrightText: 2026
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef FCITX_NOTIFICATIONITEM_TRAYMENU_H_
#define FCITX_NOTIFICATIONITEM_TRAYMENU_H_

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "fcitx-utils/event.h"
#include "fcitx/inputcontext.h"

typedef struct _XDisplay Display;
typedef struct _cairo cairo_t;
typedef struct _cairo_surface cairo_surface_t;
typedef struct _PangoFontMap PangoFontMap;
typedef struct _PangoContext PangoContext;
typedef union _XEvent XEvent;
using X11Window = unsigned long;
using X11Colormap = unsigned long;
using X11Visual = struct _XVisual;

namespace fcitx {

class NotificationItem;

class TrayMenu {
public:
    explicit TrayMenu(NotificationItem *parent);
    ~TrayMenu();

    bool available();
    void show(int x, int y);
    void hide();
    bool visible() const { return visible_; }

private:
    enum class ItemType { Header, Entry, Separator };

    struct Item {
        ItemType type = ItemType::Entry;
        std::string label;
        std::string hint;
        bool checked = false;
        bool checkable = false;
        bool enabled = true;
        std::vector<Item> children;
        std::function<void()> activate;
        int y = 0;
        int h = 0;
    };

    struct Popup {
        X11Window window = 0;
        cairo_surface_t *surface = nullptr;
        cairo_t *cr = nullptr;
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        int hover = -1;
        bool hasCheck = false;
        std::vector<Item> *items = nullptr;
    };

    struct MonitorRect {
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
    };

    int scaled(double v) const;
    int shadowSize() const;
    void ensureDisplay();
    void closeDisplay();
    void updateScale();
    MonitorRect monitorAt(int x, int y) const;
    void rebuild();
    void layout(Popup &popup, std::vector<Item> &items, bool header);
    void paint(Popup &popup, bool header);
    void createPopup(Popup &popup);
    void destroyPopup(Popup &popup);
    void showSubmenu(int index);
    void hideSubmenu();
    void handleEvent(XEvent &event);
    void watchOutsideInput(bool enable);
    void handleOutsideInput(XEvent &event);
    int hitTest(Popup &popup, int x, int y) const;
    void activateItem(Item &item);
    void drawRoundRect(cairo_t *cr, double x, double y, double w, double h,
                       double r);
    void drawText(cairo_t *cr, const std::string &text, double x, double y,
                  double size, bool bold, double r, double g, double b,
                  double boxH = -1.0, double boxW = -1.0);
    std::pair<int, int> textSize(const std::string &text, double size,
                                 bool bold);

    NotificationItem *parent_;
    Display *dpy_ = nullptr;
    int screen_ = 0;
    X11Visual *visual_ = nullptr;
    X11Colormap colormap_ = 0;
    bool ownColormap_ = false;
    int depth_ = 0;
    double scale_ = 1.0;
    PangoFontMap *fontMap_ = nullptr;
    PangoContext *context_ = nullptr;
    Popup main_;
    Popup sub_;
    std::vector<Item> items_;
    std::vector<Item> subItems_;
    int openSubIndex_ = -1;
    bool visible_ = false;
    int xiOpcode_ = -1;
    int escapeKey_ = 0;
    TrackableObjectReference<InputContext> ic_;
    std::unique_ptr<EventSourceIO> ioEvent_;
    std::unique_ptr<EventSourceTime> activateTimer_;
};

} // namespace fcitx

#endif
