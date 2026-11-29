// ==WindhawkMod==
// @id              sharp-and-flush
// @name            Sharp & Flush
// @description     Square corners and no gaps for everything that opens from the taskbar
// @version         0.4
// @author          akilluminati47
// @github          https://github.com/akilluminati47
// @include         explorer.exe
// @include         ShellExperienceHost.exe
// @include         StartMenuExperienceHost.exe
// @include         SearchHost.exe
// @include         ShellHost.exe
// @architecture    x86-64
// @compilerOptions -lole32 -loleaut32 -lruntimeobject -lgdi32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Sharp & Flush

Everything that opens from the taskbar gets 90° corners and sits right on
the taskbar (and on the screen edge, for the panels in the corner). Same
open animations as Windows.

- Start and Search
- Taskbar button menus (right-click) and thumbnails (hover)
- Quick Settings, notifications, calendar and toasts
- Tray overflow and taskbar context menus
- Desktop and File Explorer right-click menus (square only)

Turn either part off in the settings for the Windows 11 look.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- sharp: true
  $name: Square corners
- flush: true
  $name: No gaps
  $description: Against the taskbar, and the screen edge for corner panels
- start: true
  $name: Start and Search too
- menus: true
  $name: Desktop and File Explorer menus square too
*/
// ==/WindhawkModSettings==

// Every taskbar popup is a visible panel inside a transparent container that
// leaves room for a shadow (12 px on Windows 11). "Flush" shifts the
// container by exactly the gap between the panel and the taskbar or the
// screen edge, measured each time, so the panel touches it while its size,
// content and animations stay Windows'. "Sharp" sets every corner radius in
// the popup to 0. Everything changed is recorded and put back on unload.
//
// Where the popups live (Windows 11 26H2):
//   ShellExperienceHost  button menus, notifications + calendar (CoreWindows)
//   StartMenuExperienceHost / SearchHost   Start / Search (CoreWindows)
//   ShellHost            Quick Settings (XAML island, persistent #L2Frame)
//   explorer             thumbnails (full-monitor island, Taskbar.FlyoutFrame),
//                        tray overflow, taskbar context menus (popups)
//
// CoreWindows are reached through Window::Current on their threads. The
// islands are found once with XAML diagnostics, which are let go again a few
// seconds later; after that only plain XAML events are used.

#include <dwmapi.h>
#include <xamlom.h>
#ifdef WH_TEST
#include <psapi.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#undef GetCurrentTime

#include <winrt/base.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.h>

namespace wf = winrt::Windows::Foundation;
namespace wux = winrt::Windows::UI::Xaml;
namespace wuxc = wux::Controls;
using wux::Media::VisualTreeHelper;

enum class Role { Explorer, Shell, Start, Search, ShellHost, Other };
Role g_role = Role::Other;

std::atomic<bool> g_sharp{true};
std::atomic<bool> g_flush{true};
std::atomic<bool> g_start{true};
std::atomic<bool> g_menus{true};
std::atomic<bool> g_unloading{false};

void LoadSettings() {
    g_sharp = Wh_GetIntSetting(L"sharp") != 0;
    g_flush = Wh_GetIntSetting(L"flush") != 0;
    g_start = Wh_GetIntSetting(L"start") != 0;
    g_menus = Wh_GetIntSetting(L"menus") != 0;
}

////////////////////////////////////////////////////////////////////////////////
// Screen helpers

// Where the taskbar of a monitor is: bottom (true) or top, and its inner edge.
bool GetTaskbarEdge(HMONITOR monitor, bool* bottom, LONG* edge, MONITORINFO* info = nullptr) {
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(monitor, &mi)) {
        return false;
    }
    if (info) {
        *info = mi;
    }
    if (mi.rcWork.bottom < mi.rcMonitor.bottom) {
        *bottom = true;
        *edge = mi.rcWork.bottom;
        return true;
    }
    if (mi.rcWork.top > mi.rcMonitor.top) {
        *bottom = false;
        *edge = mi.rcWork.top;
        return true;
    }
    return false;
}

HMONITOR CursorMonitor() {
    POINT pt;
    GetCursorPos(&pt);
    return MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
}

std::wstring ThreadName(DWORD threadId) {
    using GetThreadDescription_t = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    static auto getThreadDescription = (GetThreadDescription_t)GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
    std::wstring name;
    HANDLE thread =
        getThreadDescription ? OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId) : nullptr;
    if (thread) {
        PWSTR description = nullptr;
        if (SUCCEEDED(getThreadDescription(thread, &description)) && description) {
            name = description;
            LocalFree(description);
        }
        CloseHandle(thread);
    }
    return name;
}

////////////////////////////////////////////////////////////////////////////////
// Changes, recorded per UI thread so they can be put back

struct CornerChange {
    winrt::weak_ref<wux::DependencyObject> element;
    wux::CornerRadius radius;
};
struct MarginChange {
    winrt::weak_ref<wux::FrameworkElement> element;
    wux::Thickness margin;
};
struct CanvasChange {
    winrt::weak_ref<wux::FrameworkElement> element;
    double top;
};

struct Changes {
    std::vector<CornerChange> corners;
    std::vector<MarginChange> margins;
    std::vector<CanvasChange> canvas;
};
thread_local Changes* t_changes;

Changes& GetChanges() {
    if (!t_changes) {
        t_changes = new Changes();
    }
    return *t_changes;
}

bool GetRadius(wux::DependencyObject const& e, wux::CornerRadius* r) {
    if (auto x = e.try_as<wuxc::Border>()) {
        *r = x.CornerRadius();
    } else if (auto x = e.try_as<wuxc::Grid>()) {
        *r = x.CornerRadius();
    } else if (auto x = e.try_as<wuxc::ContentPresenter>()) {
        *r = x.CornerRadius();
    } else if (auto x = e.try_as<wuxc::Control>()) {
        *r = x.CornerRadius();
    } else {
        return false;
    }
    return true;
}

void SetRadius(wux::DependencyObject const& e, wux::CornerRadius const& r) {
    if (auto x = e.try_as<wuxc::Border>()) {
        x.CornerRadius(r);
    } else if (auto x = e.try_as<wuxc::Grid>()) {
        x.CornerRadius(r);
    } else if (auto x = e.try_as<wuxc::ContentPresenter>()) {
        x.CornerRadius(r);
    } else if (auto x = e.try_as<wuxc::Control>()) {
        x.CornerRadius(r);
    }
}

// Every rounded corner in the subtree becomes square.
void SquareAll(wux::DependencyObject const& e, int depth = 0) {
    if (!e || depth > 64) {
        return;
    }
    wux::CornerRadius r;
    if (GetRadius(e, &r) && (r.TopLeft > 0 || r.TopRight > 0 || r.BottomRight > 0 || r.BottomLeft > 0)) {
        GetChanges().corners.push_back({winrt::make_weak(e), r});
        SetRadius(e, wux::CornerRadius{0, 0, 0, 0});
    }
    int count = VisualTreeHelper::GetChildrenCount(e);
    for (int i = 0; i < count; i++) {
        SquareAll(VisualTreeHelper::GetChild(e, i), depth + 1);
    }
}

thread_local bool t_settingMargin;

// Margin is recorded the first time it's changed.
void SetMargin(wux::FrameworkElement const& e, wux::Thickness const& m) {
    auto& margins = GetChanges().margins;
    bool known = std::any_of(margins.begin(), margins.end(),
                             [&](MarginChange const& c) { return c.element.get() == e; });
    if (!known) {
        margins.push_back({winrt::make_weak(e), e.Margin()});
    }
    t_settingMargin = true;
    e.Margin(m);
    t_settingMargin = false;
}

void SetCanvasTop(wux::FrameworkElement const& e, double top) {
    auto& canvas = GetChanges().canvas;
    bool known = std::any_of(canvas.begin(), canvas.end(),
                             [&](CanvasChange const& c) { return c.element.get() == e; });
    if (!known) {
        canvas.push_back({winrt::make_weak(e), wuxc::Canvas::GetTop(e)});
    }
    wuxc::Canvas::SetTop(e, top);
}

// Records of elements that are gone (explorer makes a new thumbnail card for
// each showing) are dropped, or they'd pile up.
void PruneChanges() {
    if (auto* c = t_changes) {
        std::erase_if(c->corners, [](CornerChange const& x) { return !x.element.get(); });
        std::erase_if(c->margins, [](MarginChange const& x) { return !x.element.get(); });
        std::erase_if(c->canvas, [](CanvasChange const& x) { return !x.element.get(); });
    }
}

void RestoreChanges() {
    auto* c = t_changes;
    if (!c) {
        return;
    }
    t_changes = nullptr;
    for (auto& x : c->corners) {
        if (auto e = x.element.get()) {
            try {
                SetRadius(e, x.radius);
            } catch (...) {
            }
        }
    }
    t_settingMargin = true;
    for (auto& x : c->margins) {
        if (auto e = x.element.get()) {
            try {
                e.Margin(x.margin);
            } catch (...) {
            }
        }
    }
    t_settingMargin = false;
    for (auto& x : c->canvas) {
        if (auto e = x.element.get()) {
            try {
                wuxc::Canvas::SetTop(e, x.top);
            } catch (...) {
            }
        }
    }
    delete c;
}

////////////////////////////////////////////////////////////////////////////////
// Finding elements

wux::FrameworkElement FindByName(wux::DependencyObject const& e, std::wstring_view name, int depth = 0) {
    if (!e || depth > 24) {
        return nullptr;
    }
    int count = VisualTreeHelper::GetChildrenCount(e);
    for (int i = 0; i < count; i++) {
        auto child = VisualTreeHelper::GetChild(e, i);
        auto fe = child.try_as<wux::FrameworkElement>();
        if (fe && fe.Name() == name) {
            return fe;
        }
        if (auto found = FindByName(child, name, depth + 1)) {
            return found;
        }
    }
    return nullptr;
}

wux::FrameworkElement FindByClass(wux::DependencyObject const& e, std::wstring_view cls, int maxDepth,
                                  int depth = 0) {
    if (!e || depth > maxDepth) {
        return nullptr;
    }
    if (winrt::get_class_name(e) == cls) {
        return e.try_as<wux::FrameworkElement>();
    }
    int count = VisualTreeHelper::GetChildrenCount(e);
    for (int i = 0; i < count; i++) {
        if (auto found = FindByClass(VisualTreeHelper::GetChild(e, i), cls, maxDepth, depth + 1)) {
            return found;
        }
    }
    return nullptr;
}

////////////////////////////////////////////////////////////////////////////////
// Flush rules: container (whose margin moves) and the visible panel in it

struct Rule {
    PCWSTR root;       // class of the popup's root element
    PCWSTR container;  // element shifted (by name; the root itself if null)
    PCWSTR panel;      // the visible panel inside it (by name)
    bool bottom;       // against the taskbar
    bool right;        // against the right screen edge
    bool children;     // shift the container's children (its parent places it)
    bool joinAbove;    // also close the space above it (stacked panels touch)
    bool top;          // grow up to the top of the screen (full-height panels)
};

constexpr Rule kRules[] = {
    {L"JumpViewUI.TaskbarJumpListFrame", L"JumpListGrid", L"JumpListRestyledAcrylic", true, false, false, false,
     false},
    // Notifications and calendar: one column, screen top to taskbar, on the
    // screen edge.
    {L"ActionCenter.NotificationCenterPage", L"CalendarCenterGrid", L"CalendarCenterGrid", true, false, false, true,
     false},
    {L"ActionCenter.NotificationCenterPage", L"RootGrid", L"CalendarCenterGrid", false, true, false, false, false},
    {L"ActionCenter.NotificationCenterPage", L"RootGrid", L"NotificationCenterGrid", false, false, false, false,
     true},
    {L"ControlCenter.ControlCenterPage", L"RootContent", L"ControlCenterRegion", true, true, false, false, false},
    {L"SystemTray.NotificationAreaOverflow", L"OverflowRootGrid", L"OverflowFlyoutBackgroundBorder", true, false,
     true, false, false},
    {L"StartMenu.StartBlendedFlexFrame", L"FrameRoot", L"AcrylicBorder", true, false, false, false, false},
    {L"Cortana.UI.Views.TaskbarSearchPage", L"RootGrid", L"AppBorder", true, false, false, false, false},
    // Toasts: in the corner, like Quick Settings. Only the view that shows
    // one has a size; the empty ones measure out of range and are skipped.
    {L"ActionCenter.ToastCenterPage", L"ToastCenterView", L"FlexibleNormalToastView", true, true, false, false,
     false},
    {L"ActionCenter.ToastCenterPage", L"ToastCenterView", L"FlexiblePriorityToastView", true, true, false, false,
     false},
};

bool TaskbarAtBottom(HMONITOR monitor) {
    bool bottom;
    LONG edge;
    return GetTaskbarEdge(monitor, &bottom, &edge) && bottom;
}

// Where an element sits in an ancestor, from layout rather than rendering:
// open animations move elements without moving their layout, so this is
// where they come to rest.
wf::Point LayoutOffset(wux::FrameworkElement const& element, wux::DependencyObject const& ancestor) {
    wf::Point offset{0, 0};
    int levels = 0;
    for (wux::DependencyObject e = element; e && e != ancestor && levels < 32; levels++) {
        if (auto fe = e.try_as<wux::FrameworkElement>()) {
            auto slot = wux::Controls::Primitives::LayoutInformation::GetLayoutSlot(fe);
            auto em = fe.Margin();
            offset.X += (float)(slot.X + em.Left);
            offset.Y += (float)(slot.Y + em.Top);
            // Smaller than its slot (a toast in its column): placed by its
            // alignment; stretched ones that can't fill are centered.
            double freeW = slot.Width - em.Left - em.Right - fe.ActualWidth();
            double freeH = slot.Height - em.Top - em.Bottom - fe.ActualHeight();
            if (freeW > 0.5) {
                auto a = fe.HorizontalAlignment();
                offset.X += (float)(a == wux::HorizontalAlignment::Left    ? 0
                                    : a == wux::HorizontalAlignment::Right ? freeW
                                                                           : freeW / 2);
            }
            if (freeH > 0.5) {
                auto a = fe.VerticalAlignment();
                offset.Y += (float)(a == wux::VerticalAlignment::Top      ? 0
                                    : a == wux::VerticalAlignment::Bottom ? freeH
                                                                          : freeH / 2);
            }
        }
        e = VisualTreeHelper::GetParent(e);
    }
    return offset;
}

bool BorderOf(wux::DependencyObject const& e, wux::Thickness* t) {
    if (auto b = e.try_as<wuxc::Border>()) {
        *t = b.BorderThickness();
    } else if (auto g = e.try_as<wuxc::Grid>()) {
        *t = g.BorderThickness();
    } else if (auto c = e.try_as<wuxc::Control>()) {
        *t = c.BorderThickness();
    } else {
        return false;
    }
    return t->Left > 0 || t->Top > 0 || t->Right > 0 || t->Bottom > 0;
}

// A panel's 1px outline is nearly see-through, so a panel only looks flush
// once its outline is past the edge. It's the panel's own border, or for a
// control without one (toasts), that of an element of its size inside it.
wux::Thickness Outline(wux::FrameworkElement const& panel) {
    wux::Thickness t{};
    if (BorderOf(panel, &t) || panel.try_as<wuxc::Border>() || panel.try_as<wuxc::Grid>()) {
        return t;
    }
    wux::DependencyObject e = panel;
    for (int depth = 0; depth < 4 && e && VisualTreeHelper::GetChildrenCount(e) > 0; depth++) {
        int count = VisualTreeHelper::GetChildrenCount(e);
        for (int i = 0; i < count; i++) {
            auto child = VisualTreeHelper::GetChild(e, i).try_as<wux::FrameworkElement>();
            if (child && std::abs(child.ActualWidth() - panel.ActualWidth()) < 0.5 &&
                std::abs(child.ActualHeight() - panel.ActualHeight()) < 0.5 && BorderOf(child, &t)) {
                return t;
            }
        }
        e = VisualTreeHelper::GetChild(e, 0);
    }
    return wux::Thickness{};
}

HMONITOR ThreadMonitor();
void ApplyRule(wux::FrameworkElement const& root, Rule const& rule, bool settle = true);

bool IsStartOrSearch(std::wstring_view cls) {
    return cls == L"StartMenu.StartBlendedFlexFrame" || cls == L"Cortana.UI.Views.TaskbarSearchPage" ||
           cls == L"Windows.UI.Xaml.Controls.Canvas";
}

// Windows writes some containers' margins again as a popup reopens (button
// menus, after quick opening and closing, without being hidden in between).
// Each such write is corrected right away, before it's drawn.
struct MarginWatch {
    winrt::weak_ref<wux::FrameworkElement> element;
    int64_t token;
};
thread_local std::vector<MarginWatch>* t_marginWatches;
thread_local bool t_inRule;

void WatchMargin(wux::FrameworkElement const& container, wux::FrameworkElement const& root, Rule const* rule) {
    if (!t_marginWatches) {
        t_marginWatches = new std::vector<MarginWatch>();
    }
    auto& watches = *t_marginWatches;
    std::erase_if(watches, [](MarginWatch const& w) { return !w.element.get(); });
    for (auto& w : watches) {
        if (w.element.get() == container) {
            return;
        }
    }
    auto weakRoot = winrt::make_weak(root);
    int64_t token = container.RegisterPropertyChangedCallback(
        wux::FrameworkElement::MarginProperty(),
        [weakRoot, rule](wux::DependencyObject const& sender, wux::DependencyProperty const&) {
            if (t_settingMargin || g_unloading) {
                return;
            }
            try {
                // Windows' own write: what unloading puts back from now on.
                auto fe = sender.as<wux::FrameworkElement>();
                if (auto* c = t_changes) {
                    for (auto& m : c->margins) {
                        if (m.element.get() == fe) {
                            m.margin = fe.Margin();
                        }
                    }
                }
                if (t_inRule || !g_flush || (!g_start && IsStartOrSearch(rule->root))) {
                    return;
                }
                if (auto root = weakRoot.get(); root && TaskbarAtBottom(ThreadMonitor())) {
                    // Every rule on this container (notifications: two), and
                    // inside Windows' own change: no forced layout here.
                    for (auto const& r : kRules) {
                        if (!r.children && r.container && rule->container && wcscmp(r.root, rule->root) == 0 &&
                            wcscmp(r.container, rule->container) == 0) {
                            ApplyRule(root, r, false);
                        }
                    }
                }
            } catch (...) {
            }
        });
    watches.push_back({winrt::make_weak(container), token});
}

void UnwatchMargins() {
    auto* watches = t_marginWatches;
    t_marginWatches = nullptr;
    if (!watches) {
        return;
    }
    for (auto& w : *watches) {
        if (auto e = w.element.get()) {
            try {
                e.UnregisterPropertyChangedCallback(wux::FrameworkElement::MarginProperty(), w.token);
            } catch (...) {
            }
        }
    }
    delete watches;
}

void ApplyRuleOnce(wux::FrameworkElement const& root, Rule const& rule, bool settle);

void ApplyRule(wux::FrameworkElement const& root, Rule const& rule, bool settle) {
    if (t_inRule) {
        return;
    }
    t_inRule = true;
    try {
        ApplyRuleOnce(root, rule, settle);
    } catch (...) {
        t_inRule = false;
        throw;
    }
    t_inRule = false;
}

void ApplyRuleOnce(wux::FrameworkElement const& root, Rule const& rule, bool settle) {
    auto container = rule.container ? FindByName(root, rule.container) : root;
    if (!container) {
        return;
    }
    auto panel = std::wstring_view(rule.panel) == rule.container ? container : FindByName(container, rule.panel);
    if (!panel || container.ActualHeight() <= 0) {
        return;
    }
    if (!rule.children) {
        WatchMargin(container, root, &rule);
    }
    // With "children", the container stays put and its gap is all inside it.
    auto m = rule.children ? wux::Thickness{} : container.Margin();
    auto offset = LayoutOffset(panel, container);
    wf::Point corner{offset.X + (float)panel.ActualWidth(), offset.Y + (float)panel.ActualHeight()};
    auto border = Outline(panel);
    double down = rule.bottom ? m.Bottom + (container.ActualHeight() - corner.Y) + border.Bottom : 0;
    double right = rule.right ? m.Right + (container.ActualWidth() - corner.X) + border.Right : 0;
#ifdef WH_TEST
    Wh_Log(L"rule %s: container %.0fx%.0f m.b=%.0f panel corner %.0f,%.0f -> down %.1f right %.1f", rule.container,
           container.ActualWidth(), container.ActualHeight(), m.Bottom, corner.X, corner.Y, down, right);
#endif
    // Only real gaps, and only Windows-sized ones.
    down = (down >= 0.5 && down <= 40) ? down : 0;
    right = (right >= 0.5 && right <= 40) ? right : 0;
    if (rule.top && !rule.children) {
        // Grows (not moves) up to the screen top, outline past the edge.
        double up = m.Top + offset.Y + border.Top;
        if (up >= 0.5 && up <= 40) {
            auto tm = container.Margin();
            tm.Top -= up;
            SetMargin(container, tm);
            if (settle) {
                container.UpdateLayout();
            }
        }
        return;
    }
    // Bottom already flush: now let the panel above reach this one, over both
    // see-through outlines where they meet.
    double join = -2 * border.Top;
    if (rule.joinAbove && !rule.children && std::abs(container.Margin().Top - join) > 0.1 && !down) {
        auto jm = container.Margin();
        jm.Top = join;
        SetMargin(container, jm);
        if (settle) {
            container.UpdateLayout();
        }
        return;
    }
    if (!down && !right) {
        return;
    }
    auto shift = [&](wux::FrameworkElement const& e) {
        auto em = e.Margin();
        em.Top += down;
        em.Bottom -= down;
        em.Left += right;
        em.Right -= right;
        SetMargin(e, em);
    };
    if (rule.children) {
        int count = VisualTreeHelper::GetChildrenCount(container);
        for (int i = 0; i < count; i++) {
            if (auto child = VisualTreeHelper::GetChild(container, i).try_as<wux::FrameworkElement>()) {
                shift(child);
            }
        }
    } else {
        shift(container);
    }
    // Islands that are hidden between showings keep their last layout
    // otherwise.
    if (settle) {
        container.UpdateLayout();
    }
}

// One popup surface, whatever process it's in.
void ApplySurface(wux::FrameworkElement const& content, HMONITOR monitor) {
    if (!content || g_unloading) {
        return;
    }
    auto cls = winrt::get_class_name(content);
    bool isStartOrSearch = cls == L"StartMenu.StartBlendedFlexFrame" || cls == L"Cortana.UI.Views.TaskbarSearchPage" ||
                           cls == L"Windows.UI.Xaml.Controls.Canvas";
    if (isStartOrSearch && !g_start) {
        return;
    }
    if (g_flush && TaskbarAtBottom(monitor)) {
        for (auto& rule : kRules) {
            auto root = cls == rule.root ? content : FindByClass(content, rule.root, 4);
            if (root) {
                ApplyRule(root, rule);
            }
        }
        // Classic Start: the frame's Canvas.Top leaves the gap.
        if (cls == L"Windows.UI.Xaml.Controls.Canvas") {
            if (auto frame = FindByClass(content, L"StartDocked.StartSizingFrame", 3)) {
                double top = content.ActualHeight() - frame.ActualHeight();
                if (top > 0 && std::abs(wuxc::Canvas::GetTop(frame) - top) > 0.5) {
                    SetCanvasTop(frame, top);
                }
            }
        }
    }
    if (g_sharp) {
        PruneChanges();
        SquareAll(content);
    }
}

////////////////////////////////////////////////////////////////////////////////
// Thumbnails (explorer): a full-monitor island; the card is HoverFlyoutGrid,
// placed with Canvas.Top by explorer on every hover.

thread_local bool t_movingThumbs;

// Explorer sets the card's Canvas.Top on every hover. The correction found
// last time is added the moment it does, so the card appears, slides in and
// fades out where it rests, with no second movement. Measuring after layout
// only fine-tunes it (and finds it the first time).
thread_local bool t_thumbBaseKnown;
thread_local double t_thumbBase;   // explorer's latest Canvas.Top
thread_local double t_thumbShift;  // the correction on top of it, DIPs

BOOL CALLBACK FindVisibleThumbsWindow(HWND h, LPARAM p) {
    WCHAR cls[64];
    if (IsWindowVisible(h) && GetClassNameW(h, cls, ARRAYSIZE(cls)) &&
        _wcsicmp(cls, L"XamlExplorerHostIslandWindow") == 0) {
        *(HWND*)p = h;
        return FALSE;
    }
    return TRUE;
}

// The thumbnails' island window (same thread as its XAML), while shown.
HWND VisibleThumbsWindow() {
    HWND h = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), FindVisibleThumbsWindow, (LPARAM)&h);
    return h;
}


// Explorer clips the thumbnails' island window to where it put the card (a
// window region): the region moves down with the card, or the card's bottom
// edge would be cut off. Explorer's regions are moved as it sets them; the one
// already set is moved when the correction changes.
using SetWindowRgn_t = decltype(&SetWindowRgn);
SetWindowRgn_t SetWindowRgn_Original;

// Per island window (each monitor can have its own).
struct IslandRegion {
    HWND island;
    int shift;     // px the card is moved by: explorer's regions move by it too
    LONG cardTop;  // px, the card's top as this mod placed it
};
SRWLOCK g_regionLock = SRWLOCK_INIT;
std::vector<IslandRegion> g_regions;

int RegionShiftFor(HWND island) {
    int shift = 0;
    AcquireSRWLockShared(&g_regionLock);
    for (auto& r : g_regions) {
        if (r.island == island) {
            shift = r.shift;
        }
    }
    ReleaseSRWLockShared(&g_regionLock);
    return shift;
}

void SetRegionFor(HWND island, int shift, LONG cardTop) {
    AcquireSRWLockExclusive(&g_regionLock);
    std::erase_if(g_regions, [](IslandRegion const& r) { return !IsWindow(r.island); });
    auto it = std::find_if(g_regions.begin(), g_regions.end(), [&](IslandRegion const& r) { return r.island == island; });
    if (it != g_regions.end()) {
        it->shift = shift;
        it->cardTop = cardTop;
    } else {
        g_regions.push_back({island, shift, cardTop});
    }
    ReleaseSRWLockExclusive(&g_regionLock);
}

// The island's region top (explorer puts it at the card's top), or LONG_MIN.
LONG RegionTop(HWND island) {
    RECT box;
    int type = GetWindowRgnBox(island, &box);
    return (type == SIMPLEREGION || type == COMPLEXREGION) ? box.top : LONG_MIN;
}

// Moves the island's region by dy.
void MoveIslandRegion(HWND island, LONG dy) {
    if (!island || !dy || !SetWindowRgn_Original) {
        return;
    }
    HRGN rgn = CreateRectRgn(0, 0, 0, 0);
    int type = GetWindowRgn(island, rgn);
    if (type == SIMPLEREGION || type == COMPLEXREGION) {
        OffsetRgn(rgn, 0, dy);
        if (SetWindowRgn_Original(island, rgn, TRUE)) {
            return;  // the window owns the region now
        }
    }
    DeleteObject(rgn);
}

// Back to explorer's own for this thread's islands: the region where it put
// the card.
void RestoreIslandRegions() {
    AcquireSRWLockExclusive(&g_regionLock);
    std::vector<IslandRegion> mine;
    std::erase_if(g_regions, [&](IslandRegion const& r) {
        if (GetWindowThreadProcessId(r.island, nullptr) != GetCurrentThreadId()) {
            return false;
        }
        mine.push_back(r);
        return true;
    });
    ReleaseSRWLockExclusive(&g_regionLock);
    for (auto& r : mine) {
        if (r.shift && RegionTop(r.island) == r.cardTop) {
            MoveIslandRegion(r.island, -r.shift);
        }
    }
}

void MoveThumbs(wux::FrameworkElement const& grid, double top) {
    t_movingThumbs = true;
    SetCanvasTop(grid, top);
    t_movingThumbs = false;
}

// Explorer placed the card (called from its Canvas.Top change).
void OnThumbsPlaced(wux::FrameworkElement const& grid) {
    t_thumbBase = wuxc::Canvas::GetTop(grid);
    t_thumbBaseKnown = true;
    PruneChanges();
    // What's put back on unload is explorer's own latest value.
    for (auto& c : GetChanges().canvas) {
        if (c.element.get() == grid) {
            c.top = t_thumbBase;
        }
    }
    HWND island = VisibleThumbsWindow();
    HMONITOR monitor = island ? MonitorFromWindow(island, MONITOR_DEFAULTTONEAREST) : CursorMonitor();
#ifdef WH_TEST
    Wh_Log(L"thumbs placed at %.1f (island %d), shift %.1f", t_thumbBase, island != nullptr, t_thumbShift);
#endif
    if (g_flush && !g_unloading && t_thumbShift != 0 && TaskbarAtBottom(monitor)) {
        MoveThumbs(grid, t_thumbBase + t_thumbShift);
    }
}

void Schedule(bool now = true);

// The card's grid is made on the first hover (and could be remade): watched
// from when it's first found.
struct ThumbsWatch {
    winrt::weak_ref<wux::FrameworkElement> grid;
    int64_t topToken;
    winrt::event_token sizeToken;
};
thread_local ThumbsWatch* t_thumbsWatch;

void UnwatchThumbs() {
    auto* w = t_thumbsWatch;
    t_thumbsWatch = nullptr;
    if (!w) {
        return;
    }
    if (auto grid = w->grid.get()) {
        try {
            grid.UnregisterPropertyChangedCallback(wuxc::Canvas::TopProperty(), w->topToken);
            grid.SizeChanged(w->sizeToken);
        } catch (...) {
        }
    }
    delete w;
}

void WatchThumbs(wux::FrameworkElement const& grid) {
    if (t_thumbsWatch && t_thumbsWatch->grid.get() == grid) {
        return;
    }
    UnwatchThumbs();
    auto* w = new ThumbsWatch{winrt::make_weak(grid)};
#ifdef WH_TEST
    Wh_Log(L"thumbs: watching the card grid, top %.1f", wuxc::Canvas::GetTop(grid));
#endif
    w->topToken = grid.RegisterPropertyChangedCallback(
        wuxc::Canvas::TopProperty(), [](wux::DependencyObject const& sender, wux::DependencyProperty const&) {
#ifdef WH_TEST
            Wh_Log(L"thumbs: Canvas.Top changed to %.1f (ours %d)",
                   wuxc::Canvas::GetTop(sender.as<wux::FrameworkElement>()), (int)t_movingThumbs);
#endif
            if (t_movingThumbs) {
                return;
            }
            try {
                OnThumbsPlaced(sender.as<wux::FrameworkElement>());
            } catch (...) {
            }
            Schedule(false);
        });
    w->sizeToken = grid.SizeChanged([](auto&&, auto&&) { Schedule(false); });
    t_thumbsWatch = w;
    // A new card, not moved by this mod yet: what's there is explorer's, and
    // the correction found before applies to it too.
    OnThumbsPlaced(grid);
}

void ApplyThumbnails(wux::FrameworkElement const& frame) {
    auto grid = FindByName(frame, L"HoverFlyoutGrid");
    auto card = grid ? FindByName(grid, L"HoverFlyoutBackground") : nullptr;
    if (!card || g_unloading) {
        return;
    }
    WatchThumbs(grid);
    if (g_sharp) {
        PruneChanges();
        SquareAll(grid);
    }
    if (!g_flush || t_movingThumbs || card.ActualHeight() <= 0) {
        return;
    }
    // The island window covers the monitor the card shows on; hidden, there's
    // nothing to place.
    HWND island = VisibleThumbsWindow();
    RECT rc;
    bool bottom;
    LONG edge;
    if (!island || !GetWindowRect(island, &rc) ||
        !GetTaskbarEdge(MonitorFromWindow(island, MONITOR_DEFAULTTONEAREST), &bottom, &edge) || !bottom ||
        !frame.XamlRoot()) {
        return;
    }
    double scale = frame.XamlRoot().RasterizationScale();
    // Taskbar top in the frame's coordinates.
    double taskbarTop = (edge - rc.top) / (scale > 0 ? scale : 1);
    double top = wuxc::Canvas::GetTop(grid);
    // Canvas.Top is relative to the grid's canvas, which needn't sit at the
    // island's top edge.
    double canvasY = 0;
    if (auto canvas = VisualTreeHelper::GetParent(grid).try_as<wux::FrameworkElement>()) {
        canvasY = LayoutOffset(canvas, frame).Y;
    }
    double cardBottom = canvasY + top + LayoutOffset(card, grid).Y + card.ActualHeight();
    double gap = taskbarTop - cardBottom + Outline(card).Bottom;
#ifdef WH_TEST
    Wh_Log(L"thumbs: canvas %.1f top %.1f card %.0f bottom %.1f taskbar %.1f -> gap %.1f (shift %.1f) region %d",
           canvasY, top, card.ActualHeight(), cardBottom, taskbarTop, gap, t_thumbShift, (int)RegionTop(island));
#endif
    // Either way: a correction that went too far comes back.
    if (std::abs(gap) >= 0.5 && std::abs(gap) <= 40) {
        MoveThumbs(grid, top + gap);
        t_thumbShift = top + gap - t_thumbBase;
    }
    // The region explorer set for this card starts at its grid's top where
    // explorer put it: it goes where the grid is now. (Regions are relative
    // to the window.)
    LONG explorerTop = std::lround((canvasY + t_thumbBase) * scale);
    LONG cardTop = std::lround((canvasY + wuxc::Canvas::GetTop(grid)) * scale);
    SetRegionFor(island, cardTop - explorerTop, cardTop);
    LONG regionTop = RegionTop(island);
    if (regionTop == explorerTop && cardTop != explorerTop && std::abs(cardTop - explorerTop) <= 64) {
        MoveIslandRegion(island, cardTop - explorerTop);
    }
}

////////////////////////////////////////////////////////////////////////////////
// Per UI thread: attached roots and one timer that re-applies after changes

enum class RootKind { Window, Thumbnails, Overflow, Taskbar, QuickSettings };

struct AttachedRoot {
    RootKind kind;
    winrt::weak_ref<wux::FrameworkElement> element;
    // Thumbnails: explorer makes a new frame for each showing in the same
    // island, so the island's XamlRoot is what's kept.
    winrt::weak_ref<wux::XamlRoot> xamlRoot;
    // Property callbacks; weak, so a root Windows replaces can go.
    std::vector<std::pair<winrt::weak_ref<wux::DependencyObject>, int64_t>> callbacks;
    winrt::event_token sizeToken{};
    winrt::weak_ref<wux::FrameworkElement> sizeElement;
};

struct PlacedPopup {
    winrt::weak_ref<wuxc::Primitives::Popup> popup;
    int64_t token;
    std::shared_ptr<double> shift;  // DIPs
};

struct ThreadState {
    std::vector<AttachedRoot> roots;
    std::vector<PlacedPopup> popups;
    winrt::Windows::System::DispatcherQueueTimer timer{nullptr};
    winrt::event_token tick{};
    int ticksLeft = 0;
    // CoreWindow threads.
    winrt::event_token visibilityToken{};
    // Popup windows shown (context menus, tooltips) on island threads.
    HWINEVENTHOOK popupHook = nullptr;
};
thread_local ThreadState* t_state;

SRWLOCK g_threadsLock = SRWLOCK_INIT;
std::vector<DWORD> g_threads;

ThreadState* GetThreadState() {
    if (!t_state) {
        t_state = new ThreadState();
        AcquireSRWLockExclusive(&g_threadsLock);
        g_threads.push_back(GetCurrentThreadId());
        ReleaseSRWLockExclusive(&g_threadsLock);
    }
    return t_state;
}

HMONITOR ThreadMonitor();

// The element a root's surfaces are found in (for thumbnails, whatever the
// island shows now).
wux::FrameworkElement RootElement(AttachedRoot const& r) {
    if (auto xamlRoot = r.xamlRoot.get()) {
        if (auto content = xamlRoot.Content().try_as<wux::FrameworkElement>()) {
            return content;
        }
    }
    return r.element.get();
}

// Open popups of a root: context menus, tooltips. Square; and for the
// taskbar's own (whose top edge is the taskbar's), moved down onto it - their
// windows have transparent shadow room under the menu, so the window can't be
// the measure.
// A taskbar popup's correction is learned once, then added the moment XAML
// places the popup (sets VerticalOffset) on each opening, so menus open and
// animate where they rest. Popups are reused, so this is per popup.
thread_local bool t_movingPopup;

void MovePopup(wuxc::Primitives::Popup const& popup, double offset) {
    t_movingPopup = true;
    popup.VerticalOffset(offset);
    t_movingPopup = false;
}

std::shared_ptr<double> WatchPlacement(ThreadState& st, wuxc::Primitives::Popup const& popup) {
    std::erase_if(st.popups, [](PlacedPopup const& p) { return !p.popup.get(); });
    for (auto& p : st.popups) {
        if (p.popup.get() == popup) {
            return p.shift;
        }
    }
    auto shift = std::make_shared<double>(0.0);
    int64_t token = popup.RegisterPropertyChangedCallback(
        wuxc::Primitives::Popup::VerticalOffsetProperty(),
        [shift](wux::DependencyObject const& sender, wux::DependencyProperty const&) {
            if (t_movingPopup || g_unloading || !g_flush || *shift == 0 || !TaskbarAtBottom(CursorMonitor())) {
                return;
            }
            try {
                auto p = sender.as<wuxc::Primitives::Popup>();
                MovePopup(p, p.VerticalOffset() + *shift);
            } catch (...) {
            }
        });
    st.popups.push_back({winrt::make_weak(popup), token, shift});
    return shift;
}

void ApplyPopups(wux::FrameworkElement const& root, bool taskbar) {
    if (!root.XamlRoot()) {
        return;
    }
    bool flush = g_flush && taskbar && TaskbarAtBottom(CursorMonitor());
    for (auto const& popup : VisualTreeHelper::GetOpenPopupsForXamlRoot(root.XamlRoot())) {
        auto child = popup.Child().try_as<wux::FrameworkElement>();
        if (!child) {
            continue;
        }
        if (g_sharp) {
            SquareAll(child);
        }
        if (flush && child.ActualHeight() > 0) {
            auto shift = WatchPlacement(*t_state, popup);
            // The popup's top edge is the taskbar's: its bottom should be 0,
            // with the menu's outline past it. From layout (where the popup
            // places it), not rendering: menus slide in.
            auto slot = wux::Controls::Primitives::LayoutInformation::GetLayoutSlot(child);
            double bottom = slot.Y + child.Margin().Top + child.ActualHeight();
            double gap = -bottom + Outline(child).Bottom;
#ifdef WH_TEST
            Wh_Log(L"popup %s: offset %.1f slot.y %.1f h %.0f render bottom %.1f outline %.0f -> gap %.1f (shift %.1f)",
                   winrt::get_class_name(child).c_str(), popup.VerticalOffset(), slot.Y, child.ActualHeight(),
                   child.TransformToVisual(root).TransformPoint({0, (float)child.ActualHeight()}).Y,
                   Outline(child).Bottom, gap, *shift);
#endif
            // A correction that went too far comes back too.
            if (std::abs(gap) >= 0.5 && std::abs(gap) <= 40) {
                MovePopup(popup, popup.VerticalOffset() + gap);
                *shift += gap;
                child.UpdateLayout();
            }
        }
    }
}

void ApplyThread() {
    auto* st = t_state;
    if (!st || g_unloading) {
        return;
    }
    std::erase_if(st->roots, [](AttachedRoot const& r) { return !r.element.get() && !r.xamlRoot.get(); });
    for (auto& r : st->roots) {
        auto e = RootElement(r);
        if (!e) {
            continue;
        }
        try {
            switch (r.kind) {
                case RootKind::Window:
                    ApplySurface(e, ThreadMonitor());
                    break;
                case RootKind::Thumbnails:
                    ApplyThumbnails(e);
                    ApplyPopups(e, false);
                    break;
                case RootKind::Overflow:
                    ApplySurface(e, CursorMonitor());
                    ApplyPopups(e, false);
                    break;
                case RootKind::Taskbar:
                    ApplyPopups(e, true);
                    break;
                case RootKind::QuickSettings:
                    // #L2Frame only holds sub-pages (Wi-Fi list, sound
                    // output); the panel is the window's root page.
                    if (auto xamlRoot = e.XamlRoot()) {
                        if (auto page = xamlRoot.Content().try_as<wux::FrameworkElement>()) {
                            ApplySurface(page, CursorMonitor());
                        }
                    }
                    break;
            }
        } catch (...) {
            Wh_Log(L"Apply error %08X", (unsigned)winrt::to_hresult());
        }
    }
}

// Re-applies a few times over the next second: popups build over several
// layout passes, and slide in. now=false from inside Windows' own property
// changes: only the timer, nothing applied right there.
void Schedule(bool now) {
    auto* st = t_state;
    if (!st || g_unloading) {
        return;
    }
    try {
        if (!st->timer) {
            auto queue = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
            if (!queue) {
                return;
            }
            st->timer = queue.CreateTimer();
            st->timer.IsRepeating(true);
            st->timer.Interval(std::chrono::milliseconds{90});
            st->tick = st->timer.Tick([](auto&&, auto&&) {
                auto* st = t_state;
                if (!st) {
                    return;
                }
                ApplyThread();
                if (--st->ticksLeft <= 0) {
                    st->timer.Stop();
                }
            });
        }
        // About a second: open animations end in that time.
        st->ticksLeft = 11;
#ifdef WH_TEST
        // settings.ini diag=1: keep checking (and logging) all the time.
        if (Wh_GetIntSetting(L"diag")) {
            st->ticksLeft = 1000000;
        }
#endif
        st->timer.Start();
        if (now) {
            ApplyThread();
        }
    } catch (...) {
    }
}

// Popup windows ask the window manager for rounded corners themselves
// (context menus, tooltips, Quick Settings); those requests are answered
// with square ones.
bool IsPopupWindowClass(PCWSTR cls) {
    for (PCWSTR c : {L"Xaml_WindowedPopupClass", L"TopLevelWindowForOverflowXamlIsland", L"ControlCenterWindow",
                     L"XamlExplorerHostIslandWindow", L"Windows.UI.Core.CoreWindow"}) {
        if (_wcsicmp(cls, c) == 0) {
            return true;
        }
    }
    return false;
}

bool IsPopupWindow(HWND h) {
    WCHAR cls[64];
    return g_role != Role::Other && GetClassNameW(h, cls, ARRAYSIZE(cls)) && IsPopupWindowClass(cls);
}

using DwmSetWindowAttribute_t = decltype(&DwmSetWindowAttribute);
DwmSetWindowAttribute_t DwmSetWindowAttribute_Original;
HRESULT WINAPI DwmSetWindowAttribute_Hook(HWND h, DWORD attribute, LPCVOID value, DWORD size) {
    if (attribute == DWMWA_WINDOW_CORNER_PREFERENCE && g_sharp && !g_unloading && size == sizeof(DWORD) &&
        IsPopupWindow(h)) {
        DWORD square = DWMWCP_DONOTROUND;
        return DwmSetWindowAttribute_Original(h, attribute, &square, sizeof(square));
    }
    return DwmSetWindowAttribute_Original(h, attribute, value, size);
}

void SquareWindow(HWND h) {
    if (g_sharp && DwmSetWindowAttribute_Original && IsPopupWindow(h)) {
        DWORD square = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute_Original(h, DWMWA_WINDOW_CORNER_PREFERENCE, &square, sizeof(square));
    }
}

void CALLBACK OnPopupShown(HWINEVENTHOOK, DWORD, HWND h, LONG idObject, LONG idChild, DWORD, DWORD) {
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !h) {
        return;
    }
    WCHAR cls[64];
#ifdef WH_TEST
    if (GetClassNameW(h, cls, ARRAYSIZE(cls))) {
        Wh_Log(L"shown %s", cls);
    }
#endif
    if (GetClassNameW(h, cls, ARRAYSIZE(cls)) &&
        (_wcsicmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
         _wcsicmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
         _wcsicmp(cls, L"ControlCenterWindow") == 0 || _wcsicmp(cls, L"XamlExplorerHostIslandWindow") == 0)) {
        SquareWindow(h);
        Schedule();
    }
}

void EnsurePopupHook(ThreadState& st) {
    if (!st.popupHook) {
        st.popupHook = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, OnPopupShown,
                                       GetCurrentProcessId(), 0, WINEVENT_OUTOFCONTEXT);
    }
}

// Context menus take their rounded window clip from the menu's corner radius
// as they open, before they can be squared: so new flyouts in this process
// start square. OverlayCornerRadius is what Windows 11 flyouts and menus use
// for their outer corners (the taskbar's own buttons use another).
bool g_overlayOverridden;
DWORD g_overlayThread;
wf::IInspectable g_overlayOriginal{nullptr};

// A square corner radius as a value XAML itself made. Values given to XAML
// must not be made by this mod: a dictionary that still held one after the
// mod unloads would call into unloaded code (explorer crashes). Strings are
// made by Windows, so keys are fine.
wf::IInspectable SquareRadiusValue() {
    wuxc::Border border;
    border.CornerRadius(wux::CornerRadius{0, 0, 0, 0});
    return border.GetValue(wuxc::Border::CornerRadiusProperty());
}

void SquareFlyoutsFromStart() {
    if (g_overlayOverridden || !g_sharp || g_unloading) {
        return;
    }
    g_overlayThread = GetCurrentThreadId();
    try {
        auto resources = wux::Application::Current().Resources();
        auto key = winrt::box_value(L"OverlayCornerRadius");
        if (resources.HasKey(key)) {
            g_overlayOriginal = resources.Lookup(key);
        }
        resources.Insert(key, SquareRadiusValue());
        g_overlayOverridden = true;
        Wh_Log(L"Flyouts start square");
    } catch (...) {
        Wh_Log(L"Overlay radius error %08X", (unsigned)winrt::to_hresult());
    }
}

void RestoreFlyoutCorners() {
    if (!g_overlayOverridden || g_overlayThread != GetCurrentThreadId()) {
        return;
    }
    try {
        auto resources = wux::Application::Current().Resources();
        auto key = winrt::box_value(L"OverlayCornerRadius");
        if (g_overlayOriginal) {
            resources.Insert(key, g_overlayOriginal);
        } else {
            resources.Remove(key);
        }
    } catch (...) {
    }
    g_overlayOverridden = false;
    g_overlayOriginal = nullptr;
}

// The desktop's and File Explorer's menus are WinUI 3: explorer's own WinUI 3
// app, whose resources each XAML thread (the desktop's, each File Explorer
// window's) has a copy of. The same corner resource is set on each.
namespace mux = winrt::Microsoft::UI::Xaml;

struct SavedValue {
    wf::IInspectable value{nullptr};  // Windows' value (null: none)
};
thread_local bool t_winuiSquared;
thread_local SavedValue* t_winuiOriginal;
SRWLOCK g_winuiLock = SRWLOCK_INIT;
std::vector<DWORD> g_winuiThreads;  // threads squared

bool IsWinUIThreadSquared(DWORD tid) {
    AcquireSRWLockShared(&g_winuiLock);
    bool found = std::find(g_winuiThreads.begin(), g_winuiThreads.end(), tid) != g_winuiThreads.end();
    ReleaseSRWLockShared(&g_winuiLock);
    return found;
}

bool IsWinUIWindowClass(PCWSTR cls) {
    return _wcsicmp(cls, L"XamlExplorerHostIslandWindow_WASDK") == 0 ||
           _wcsicmp(cls, L"Microsoft.UI.Content.PopupWindowSiteBridge") == 0 || _wcsicmp(cls, L"CabinetWClass") == 0;
}

// On a WinUI 3 thread.
void SquareWinUIMenus() {
#ifdef WH_TEST
    Wh_Log(L"SquareWinUIMenus on thread %u: sharp %d menus %d squared %d module %p", GetCurrentThreadId(),
           (int)g_sharp, (int)g_menus, (int)t_winuiSquared, GetModuleHandleW(L"Microsoft.UI.Xaml.dll"));
#endif
    if (!g_sharp || !g_menus || g_unloading || t_winuiSquared || !GetModuleHandleW(L"Microsoft.UI.Xaml.dll")) {
        return;
    }
    try {
        if (auto app = mux::Application::Current()) {
            auto resources = app.Resources();
            auto key = winrt::box_value(L"OverlayCornerRadius");
            auto original = resources.HasKey(key) ? resources.Lookup(key) : nullptr;
            // Made by WinUI 3 itself (see SquareRadiusValue).
            mux::Controls::Border border;
            border.CornerRadius(mux::CornerRadius{0, 0, 0, 0});
            resources.Insert(key, border.GetValue(mux::Controls::Border::CornerRadiusProperty()));
            t_winuiOriginal = new SavedValue{original};
            t_winuiSquared = true;
            AcquireSRWLockExclusive(&g_winuiLock);
            g_winuiThreads.push_back(GetCurrentThreadId());
            ReleaseSRWLockExclusive(&g_winuiLock);
            Wh_Log(L"Desktop and File Explorer menus square (thread %u)", GetCurrentThreadId());
        }
    } catch (...) {
        Wh_Log(L"WinUI menus error %08X", (unsigned)winrt::to_hresult());
    }
}

// On a thread SquareWinUIMenus squared.
void RestoreWinUIMenus() {
    if (!t_winuiSquared) {
        return;
    }
    try {
        auto resources = mux::Application::Current().Resources();
        auto key = winrt::box_value(L"OverlayCornerRadius");
        if (t_winuiOriginal && t_winuiOriginal->value) {
            resources.Insert(key, t_winuiOriginal->value);
        } else {
            resources.Remove(key);
        }
    } catch (...) {
    }
    delete t_winuiOriginal;
    t_winuiOriginal = nullptr;
    t_winuiSquared = false;
    AcquireSRWLockExclusive(&g_winuiLock);
    std::erase(g_winuiThreads, GetCurrentThreadId());
    ReleaseSRWLockExclusive(&g_winuiLock);
}

// Threads of this process that may run WinUI 3: its island and popups, and
// File Explorer windows.
std::vector<DWORD> WinUIThreads() {
    std::vector<DWORD> threads;
    for (PCWSTR cls : {L"XamlExplorerHostIslandWindow_WASDK", L"Microsoft.UI.Content.PopupWindowSiteBridge",
                       L"CabinetWClass"}) {
        for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, cls, nullptr));) {
            DWORD pid = 0;
            DWORD tid = GetWindowThreadProcessId(h, &pid);
            if (pid == GetCurrentProcessId() && std::find(threads.begin(), threads.end(), tid) == threads.end()) {
                threads.push_back(tid);
            }
        }
    }
    return threads;
}

bool IsAttached(ThreadState& st, wux::FrameworkElement const& e) {
    auto xamlRoot = e.XamlRoot();
    return std::any_of(st.roots.begin(), st.roots.end(), [&](AttachedRoot const& r) {
        return r.element.get() == e || (xamlRoot && r.xamlRoot.get() == xamlRoot);
    });
}

void AttachRoot(RootKind kind, wux::FrameworkElement const& e) {
    // Unloading: nothing new that the unload might not reach.
    if (g_unloading) {
        return;
    }
    auto& st = *GetThreadState();
    if (IsAttached(st, e)) {
        return;
    }
    AttachedRoot r{kind, winrt::make_weak(e)};
    // Thumbnails: the card is watched once it exists (ApplyThumbnails).
    if (kind == RootKind::Thumbnails) {
        if (auto xamlRoot = e.XamlRoot()) {
            r.xamlRoot = winrt::make_weak(xamlRoot);
        }
    } else if (kind == RootKind::QuickSettings) {
        if (auto frame = e.try_as<wuxc::ContentControl>()) {
            auto token = frame.RegisterPropertyChangedCallback(wuxc::ContentControl::ContentProperty(),
                                                               [](auto&&, auto&&) { Schedule(false); });
            r.callbacks.push_back({winrt::make_weak(frame.as<wux::DependencyObject>()), token});
        }
        // Inside XAML's own layout: only the timer, nothing laid out there.
        r.sizeElement = winrt::make_weak(e);
        r.sizeToken = e.SizeChanged([](auto&&, auto&&) { Schedule(false); });
    } else if (kind == RootKind::Overflow) {
        r.sizeElement = winrt::make_weak(e);
        r.sizeToken = e.SizeChanged([](auto&&, auto&&) { Schedule(false); });
    }
    st.roots.push_back(std::move(r));
    if (kind != RootKind::Window) {
        EnsurePopupHook(st);
    }
    if (kind == RootKind::Taskbar) {
        SquareFlyoutsFromStart();
    }
    Wh_Log(L"Attached %s", winrt::get_class_name(e).c_str());
    Schedule();
}

////////////////////////////////////////////////////////////////////////////////
// CoreWindow threads (ShellExperienceHost, Start, Search)

BOOL CALLBACK FirstCoreWindow(HWND h, LPARAM p) {
    WCHAR cls[64];
    if (GetClassNameW(h, cls, ARRAYSIZE(cls)) && _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
        *(HWND*)p = h;
        return FALSE;
    }
    return TRUE;
}

HMONITOR ThreadMonitor() {
    HWND h = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), FirstCoreWindow, (LPARAM)&h);
    return h ? MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST) : CursorMonitor();
}

// CoreWindow threads attached, and island windows already looked in: the
// watcher (below) only acts on new ones.
SRWLOCK g_seenLock = SRWLOCK_INIT;
std::vector<DWORD> g_coreThreads;
std::vector<HWND> g_seenIslands;

bool CoreThreadAttached(DWORD tid) {
    AcquireSRWLockShared(&g_seenLock);
    bool found = std::find(g_coreThreads.begin(), g_coreThreads.end(), tid) != g_coreThreads.end();
    ReleaseSRWLockShared(&g_seenLock);
    return found;
}

void AttachCoreWindowThread() {
    if (g_unloading || (t_state && t_state->visibilityToken)) {
        return;
    }
    try {
        // Null while the app is still starting: tried again when it shows.
        auto window = wux::Window::Current();
        auto content = window ? window.Content().try_as<wux::FrameworkElement>() : nullptr;
        if (!window) {
            return;
        }
        auto& st = *GetThreadState();
        st.visibilityToken = window.VisibilityChanged(
            [](wf::IInspectable const&, winrt::Windows::UI::Core::VisibilityChangedEventArgs const& args) {
                if (!args.Visible() || g_unloading) {
                    return;
                }
                // Content can be swapped while hidden: attach what's there now.
                try {
                    if (auto content = wux::Window::Current().Content().try_as<wux::FrameworkElement>()) {
                        AttachRoot(RootKind::Window, content);
                    }
                } catch (...) {
                }
                Schedule();
            });
        AcquireSRWLockExclusive(&g_seenLock);
        g_coreThreads.push_back(GetCurrentThreadId());
        ReleaseSRWLockExclusive(&g_seenLock);
        if (content) {
            AttachRoot(RootKind::Window, content);
        }
    } catch (...) {
        Wh_Log(L"Attach error %08X", (unsigned)winrt::to_hresult());
    }
}

////////////////////////////////////////////////////////////////////////////////
// Running code on a UI thread

UINT g_runMsg;

LRESULT CALLBACK RunHook(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION) {
        auto* cwp = (const CWPSTRUCT*)l;
        if (cwp->message == g_runMsg && g_runMsg) {
            ((void (*)())cwp->lParam)();
        }
    }
    return CallNextHookEx(nullptr, code, w, l);
}

BOOL CALLBACK FirstWindow(HWND h, LPARAM p) {
    *(HWND*)p = h;
    return FALSE;
}

// Runs proc on a thread of this process (a sent message to one of its
// windows); false if the thread couldn't be reached in time.
bool RunOnThread(DWORD tid, void (*proc)(), UINT timeout = 5000) {
    if (tid == GetCurrentThreadId()) {
        proc();
        return true;
    }
    HWND h = nullptr;
    EnumThreadWindows(tid, FirstWindow, (LPARAM)&h);
    if (!h) {
        return false;
    }
    if (!g_runMsg) {
        g_runMsg = RegisterWindowMessageW(L"SharpAndFlush_Run");
    }
    bool ran = false;
    if (HHOOK hook = SetWindowsHookExW(WH_CALLWNDPROC, RunHook, nullptr, tid)) {
        ran = SendMessageTimeoutW(h, g_runMsg, 0, (LPARAM)proc, SMTO_NORMAL, timeout, nullptr) != 0;
        UnhookWindowsHookEx(hook);
    }
    return ran;
}

bool ThreadAlive(DWORD tid) {
    HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    if (!thread) {
        return false;
    }
    DWORD code = 0;
    bool alive = GetExitCodeThread(thread, &code) && code == STILL_ACTIVE;
    CloseHandle(thread);
    return alive;
}

// A UI thread that couldn't be reached at unload still has this mod's XAML
// callbacks: the mod then stays in memory (a small leak instead of a crash).
void StayLoaded() {
    HMODULE module;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&StayLoaded,
                       &module);
    Wh_Log(L"A UI thread couldn't be reached: staying loaded");
}

// A window created after the mod loaded: run once its thread is idle. Hooks
// still waiting are removed on unload (they'd call into unloaded code).
UINT g_laterMsg;
SRWLOCK g_laterLock = SRWLOCK_INIT;
std::vector<HHOOK> g_laterHooks;

bool TakeLaterHook(HHOOK hook) {
    AcquireSRWLockExclusive(&g_laterLock);
    bool found = std::erase(g_laterHooks, hook) > 0;
    ReleaseSRWLockExclusive(&g_laterLock);
    return found;
}

LRESULT CALLBACK LaterHook(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION && w == PM_REMOVE) {
        auto* msg = (MSG*)l;
        if (msg->message == g_laterMsg && g_laterMsg) {
            if (TakeLaterHook((HHOOK)msg->lParam)) {
                if (!g_unloading) {
                    AttachCoreWindowThread();
                }
                UnhookWindowsHookEx((HHOOK)msg->lParam);
            }
            msg->lParam = 0;
        }
    }
    return CallNextHookEx(nullptr, code, w, l);
}

void AttachCoreWindowLater(HWND h) {
    DWORD tid = GetWindowThreadProcessId(h, nullptr);
    if (!g_laterMsg) {
        g_laterMsg = RegisterWindowMessageW(L"SharpAndFlush_Later");
    }
    if (HHOOK hook = SetWindowsHookExW(WH_GETMESSAGE, LaterHook, nullptr, tid)) {
        AcquireSRWLockExclusive(&g_laterLock);
        g_laterHooks.push_back(hook);
        ReleaseSRWLockExclusive(&g_laterLock);
        if (!PostMessageW(h, g_laterMsg, 0, (LPARAM)hook) && TakeLaterHook(hook)) {
            UnhookWindowsHookEx(hook);
        }
    }
}

void RemoveLaterHooks() {
    AcquireSRWLockExclusive(&g_laterLock);
    auto hooks = std::move(g_laterHooks);
    g_laterHooks.clear();
    ReleaseSRWLockExclusive(&g_laterLock);
    for (HHOOK hook : hooks) {
        UnhookWindowsHookEx(hook);
    }
}

////////////////////////////////////////////////////////////////////////////////
// XAML diagnostics, only to find the island roots (explorer, ShellHost)

thread_local bool g_reportCompositionDiagAsDisabled;

HMODULE ThisModule() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&ThisModule, &module);
    return module;
}

constexpr GUID IID_IXamlDiagnosticsTestHooks = {
    0x735941a2, 0x3ee3, 0x495a, {0x8d, 0xa9, 0x97, 0x26, 0x27, 0x00, 0x30, 0x75}};
struct IXamlDiagnosticsTestHooks : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE UnregisterInstance(InstanceHandle handle) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryGetDispatcherQueueForObject(InstanceHandle, void**) = 0;
};

// The roots looked for, per process.
bool WatchedRoot(PCWSTR type, PCWSTR name, RootKind* kind) {
    if (g_role == Role::Explorer) {
        if (wcscmp(type, L"Taskbar.FlyoutFrame") == 0) {
            *kind = RootKind::Thumbnails;
            return true;
        }
        if (wcscmp(type, L"SystemTray.NotificationAreaOverflow") == 0) {
            *kind = RootKind::Overflow;
            return true;
        }
        if (wcscmp(type, L"Taskbar.TaskbarFrame") == 0) {
            *kind = RootKind::Taskbar;
            return true;
        }
    } else if (g_role == Role::ShellHost) {
        if (wcscmp(type, L"ControlCenter.FrameWithContentChanged") == 0 && name && wcscmp(name, L"L2Frame") == 0) {
            *kind = RootKind::QuickSettings;
            return true;
        }
    }
    return false;
}

thread_local std::vector<InstanceHandle>* t_pending;
std::atomic<int> g_rootsReported;  // watched roots the diagnostics reported
// Roots reported inside XAML's tree walk, attached just after it. Timers (not
// queued work items) so that unloading can stop them.
thread_local std::vector<std::pair<winrt::weak_ref<wux::FrameworkElement>, int>>* t_pendingRoots;
struct ReleaseTimer {
    winrt::Windows::System::DispatcherQueueTimer timer{nullptr};
    winrt::event_token tick{};
    winrt::Windows::System::DispatcherQueueTimer rootTimer{nullptr};
    winrt::event_token rootTick{};
};
thread_local ReleaseTimer* t_releaseTimer;

class Watcher : public winrt::implements<Watcher, IVisualTreeServiceCallback2, winrt::non_agile> {
   public:
    Watcher(winrt::com_ptr<IUnknown> site) : m_diag(site.as<IXamlDiagnostics>()) {
        m_diag->QueryInterface(IID_IXamlDiagnosticsTestHooks, m_hooks.put_void());
    }
    HRESULT Advise() { return m_diag.as<IVisualTreeService3>()->AdviseVisualTreeChange(this); }
    HRESULT Unadvise() { return m_diag.as<IVisualTreeService3>()->UnadviseVisualTreeChange(this); }
    void ReleaseElement(InstanceHandle h) {
        if (m_hooks) {
            m_hooks->UnregisterInstance(h);
        }
    }

   private:
    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(ParentChildRelation relation, VisualElement element,
                                                 VisualMutationType type) override;
    HRESULT STDMETHODCALLTYPE OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) noexcept override {
        return S_OK;
    }
    winrt::com_ptr<IXamlDiagnostics> m_diag;
    winrt::com_ptr<IXamlDiagnosticsTestHooks> m_hooks;
};

[[clang::no_destroy]] winrt::com_ptr<Watcher> g_watcher;
[[clang::no_destroy]] winrt::com_ptr<IUnknown> g_site;
SRWLOCK g_watcherLock = SRWLOCK_INIT;

winrt::com_ptr<Watcher> GetWatcher() {
    AcquireSRWLockShared(&g_watcherLock);
    auto w = g_watcher;
    ReleaseSRWLockShared(&g_watcherLock);
    return w;
}

void DrainReleases() {
    if (!t_pending || t_pending->empty()) {
        return;
    }
    auto pending = std::move(*t_pending);
    t_pending->clear();
    if (auto w = GetWatcher()) {
        std::sort(pending.begin(), pending.end());
        pending.erase(std::unique(pending.begin(), pending.end()), pending.end());
        for (auto h : pending) {
            w->ReleaseElement(h);
        }
    }
}

void AttachRoot(RootKind kind, wux::FrameworkElement const& e);

void AttachPendingRoots() {
    if (!t_pendingRoots) {
        return;
    }
    auto roots = std::move(*t_pendingRoots);
    t_pendingRoots->clear();
    for (auto& [weak, kind] : roots) {
        if (auto fe = weak.get(); fe && !g_unloading) {
            try {
                AttachRoot((RootKind)kind, fe);
            } catch (...) {
            }
        }
    }
}

bool EnsureReleaseTimer() {
    if (t_releaseTimer) {
        return true;
    }
    auto queue = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
    if (!queue) {
        return false;
    }
    GetThreadState();  // so that unloading reaches this thread
    auto* t = new ReleaseTimer{queue.CreateTimer()};
    t->timer.IsRepeating(false);
    t->timer.Interval(std::chrono::milliseconds{250});
    t->tick = t->timer.Tick([](auto&&, auto&&) { DrainReleases(); });
    t->rootTimer = queue.CreateTimer();
    t->rootTimer.IsRepeating(false);
    t->rootTimer.Interval(std::chrono::milliseconds{1});
    t->rootTick = t->rootTimer.Tick([](auto&&, auto&&) { AttachPendingRoots(); });
    t_releaseTimer = t;
    return true;
}

void StopReleaseTimer() {
    auto* t = t_releaseTimer;
    t_releaseTimer = nullptr;
    delete t_pendingRoots;
    t_pendingRoots = nullptr;
    if (!t) {
        return;
    }
    try {
        t->timer.Stop();
        t->timer.Tick(t->tick);
        t->rootTimer.Stop();
        t->rootTimer.Tick(t->rootTick);
    } catch (...) {
    }
    delete t;
}

// Reported elements are handed back from the dispatcher, not inside XAML's
// own tree walk.
void QueueRelease(InstanceHandle h) {
    if (!h) {
        return;
    }
    if (!t_pending) {
        t_pending = new std::vector<InstanceHandle>();
    }
    t_pending->push_back(h);
    try {
        if (EnsureReleaseTimer()) {
            t_releaseTimer->timer.Stop();
            t_releaseTimer->timer.Start();
        }
    } catch (...) {
    }
}

void QueueRoot(wux::FrameworkElement const& fe, RootKind kind) {
    if (!t_pendingRoots) {
        t_pendingRoots = new std::vector<std::pair<winrt::weak_ref<wux::FrameworkElement>, int>>();
    }
    t_pendingRoots->push_back({winrt::make_weak(fe), (int)kind});
    try {
        if (EnsureReleaseTimer()) {
            t_releaseTimer->rootTimer.Start();
        }
    } catch (...) {
    }
}

HRESULT Watcher::OnVisualTreeChange(ParentChildRelation relation, VisualElement element, VisualMutationType type) {
    QueueRelease(element.Handle);
    if (type != Add) {
        return S_OK;
    }
    QueueRelease(relation.Parent);
    RootKind kind;
    if (element.Type && WatchedRoot(element.Type, element.Name, &kind)) {
        g_rootsReported++;
        try {
            wf::IInspectable obj;
            winrt::check_hresult(m_diag->GetIInspectableFromHandle(
                element.Handle, reinterpret_cast<::IInspectable**>(winrt::put_abi(obj))));
            if (auto fe = obj.try_as<wux::FrameworkElement>(); fe && !g_unloading) {
                // Inside XAML's tree walk: attach just after it.
                QueueRoot(fe, kind);
            }
        } catch (...) {
        }
    }
    return S_OK;
}

// On, then off a few seconds later (enough to report what exists), one
// request after another on a thread of its own.
SRWLOCK g_diagLock = SRWLOCK_INIT;
HANDLE g_diagThread;
std::atomic<bool> g_diagAdvised;
std::atomic<int> g_blindResets;
std::atomic<bool> g_tapInjected;
void RequestRootSearch();

DWORD WINAPI DiagThread(LPVOID previous) {
    if (previous) {
        WaitForSingleObject((HANDLE)previous, INFINITE);
        CloseHandle((HANDLE)previous);
    }
    auto w = GetWatcher();
    if (!w || g_unloading) {
        return 0;
    }
    int reported = g_rootsReported;
    if (!g_diagAdvised) {
        g_reportCompositionDiagAsDisabled = true;
        HRESULT hr = w->Advise();
        g_reportCompositionDiagAsDisabled = false;
        g_diagAdvised = SUCCEEDED(hr);
        Wh_Log(L"Looking for popups: %08X", (unsigned)hr);
    }
    // Explorer's taskbar always exists; Quick Settings' page only counts as
    // missing if its window was shown during the look.
    bool expected = g_role == Role::Explorer;
    for (int i = 0; i < 80 && !g_unloading; i++) {
        Sleep(100);
        if (!expected) {
            HWND h = FindWindowExW(nullptr, nullptr, L"ControlCenterWindow", nullptr);
            DWORD pid = 0;
            expected = h && IsWindowVisible(h) && GetWindowThreadProcessId(h, &pid) && pid == GetCurrentProcessId();
        }
    }
    if (g_diagAdvised.exchange(false)) {
        w->Unadvise();
        Wh_Log(L"Done looking");
    }
    if (g_rootsReported != reported) {
        g_blindResets = 0;  // it sees
    }
    // Nothing reported though something should have been: a connection made
    // too early can stay blind for good. Drop it and connect anew, waiting a
    // little longer each time, a few times in a row at most.
    else if (expected && !g_unloading && g_blindResets < 5) {
        int n = ++g_blindResets;
        Wh_Log(L"Nothing reported: reconnecting (%d)", n);
        AcquireSRWLockExclusive(&g_watcherLock);
        if (g_watcher == w) {
            g_watcher = nullptr;
            g_site = nullptr;
            g_tapInjected = false;
        }
        ReleaseSRWLockExclusive(&g_watcherLock);
        for (int i = 0; i < (1 << n) * 10 && !g_unloading; i++) {
            Sleep(100);
        }
        RequestRootSearch();
    }
    return 0;
}

void LookForRoots() {
    AcquireSRWLockExclusive(&g_diagLock);
    if (!g_unloading && GetWatcher()) {
        HANDLE previous = g_diagThread;
        g_diagThread = CreateThread(nullptr, 0, DiagThread, previous, 0, nullptr);
        if (!g_diagThread && previous) {
            CloseHandle(previous);
        }
    }
    ReleaseSRWLockExclusive(&g_diagLock);
}

// {8E3B5C21-4F7A-4D90-B2E6-5A1C7D9F0E42}
constexpr CLSID CLSID_SharpTAP = {0x8e3b5c21, 0x4f7a, 0x4d90, {0xb2, 0xe6, 0x5a, 0x1c, 0x7d, 0x9f, 0x0e, 0x42}};

class SharpTAP : public winrt::implements<SharpTAP, IObjectWithSite, winrt::non_agile> {
   public:
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* site) override try {
        winrt::com_ptr<IUnknown> s;
        s.copy_from(site);
        g_site = s;
        if (s) {
            FreeLibrary(ThisModule());  // undo InitializeXamlDiagnosticsEx's reference
            if (!GetWatcher()) {
                AcquireSRWLockExclusive(&g_watcherLock);
                g_watcher = winrt::make_self<Watcher>(s);
                ReleaseSRWLockExclusive(&g_watcherLock);
            }
            LookForRoots();
        }
        return S_OK;
    } catch (...) {
        return winrt::to_hresult();
    }
    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppv) noexcept override {
        if (!g_site) {
            *ppv = nullptr;
            return E_FAIL;
        }
        return g_site.as(riid, ppv);
    }
};

template <class T>
struct SimpleFactory : winrt::implements<SimpleFactory<T>, IClassFactory, winrt::non_agile> {
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override try {
        *ppv = nullptr;
        if (outer) {
            return CLASS_E_NOAGGREGATION;
        }
        return winrt::make<T>().as(riid, ppv);
    } catch (...) {
        return winrt::to_hresult();
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL) noexcept override { return S_OK; }
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdll-attribute-on-redeclaration"

__declspec(dllexport) STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) try {
    if (rclsid == CLSID_SharpTAP) {
        *ppv = nullptr;
        return winrt::make<SimpleFactory<SharpTAP>>().as(riid, ppv);
    }
    return CLASS_E_CLASSNOTAVAILABLE;
} catch (...) {
    return winrt::to_hresult();
}

__declspec(dllexport) STDAPI DllCanUnloadNow() {
    return winrt::get_module_lock() ? S_FALSE : S_OK;
}

#pragma clang diagnostic pop

// Connects the diagnostics the first time; later calls look again.
void FindIslandRoots() {
    if (g_unloading) {
        return;
    }
    if (g_tapInjected.exchange(true)) {
        LookForRoots();
        return;
    }
    WCHAR location[MAX_PATH];
    GetModuleFileNameW(ThisModule(), location, MAX_PATH);
    HMODULE wux = LoadLibraryExW(L"Windows.UI.Xaml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto ixde = wux ? (decltype(&InitializeXamlDiagnosticsEx))GetProcAddress(wux, "InitializeXamlDiagnosticsEx")
                    : nullptr;
    HRESULT hr = E_FAIL;
    for (int i = 0; ixde && i < 10000; i++) {
        WCHAR name[64];
        wsprintfW(name, L"VisualDiagConnection%d", i + 1);
        hr = ixde(name, GetCurrentProcessId(), L"", location, CLSID_SharpTAP, nullptr);
        if (hr != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
            break;
        }
    }
    if (FAILED(hr)) {
        g_tapInjected = false;
    }
    Wh_Log(L"Diagnostics: %08X", (unsigned)hr);
}

////////////////////////////////////////////////////////////////////////////////
// Watcher: when a popup window of this process shows and isn't handled yet,
// handle it now. Processes started with Windows (or after sign-in) load the
// mod while their windows are still being built, which the first attempt can
// miss; this catches them at the latest on their first showing.

void SearchRootsWhenReady();

bool IsIslandWindowClass(PCWSTR cls) {
    if (g_role == Role::Explorer) {
        return _wcsicmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
               _wcsicmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0;
    }
    return g_role == Role::ShellHost && _wcsicmp(cls, L"ControlCenterWindow") == 0;
}

void CALLBACK OnWindowShown(HWINEVENTHOOK, DWORD event, HWND h, LONG idObject, LONG idChild, DWORD, DWORD) {
    WCHAR cls[64];
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !h || g_unloading ||
        !GetClassNameW(h, cls, ARRAYSIZE(cls))) {
        return;
    }
#ifdef WH_TEST
    if (wcsstr(cls, L"Island") || wcsstr(cls, L"Microsoft.UI") || wcsstr(cls, L"WASDK")) {
        Wh_Log(L"watcher: %s %s %p", event == EVENT_OBJECT_SHOW ? L"shown" : L"uncloaked", cls, h);
    }
#endif
    if (g_role == Role::Shell || g_role == Role::Start || g_role == Role::Search) {
        if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
            DWORD tid = GetWindowThreadProcessId(h, nullptr);
            if (!CoreThreadAttached(tid)) {
                RunOnThread(tid, AttachCoreWindowThread);
            }
        }
    } else if (g_role == Role::Explorer && IsWinUIWindowClass(cls)) {
        DWORD tid = GetWindowThreadProcessId(h, nullptr);
        if (g_sharp && g_menus && !IsWinUIThreadSquared(tid)) {
            RunOnThread(tid, SquareWinUIMenus);
        }
    } else if (IsIslandWindowClass(cls)) {
        AcquireSRWLockExclusive(&g_seenLock);
        bool seen = std::find(g_seenIslands.begin(), g_seenIslands.end(), h) != g_seenIslands.end();
        if (!seen) {
            g_seenIslands.push_back(h);
        }
        ReleaseSRWLockExclusive(&g_seenLock);
        if (!seen) {
            SearchRootsWhenReady();  // already on the watcher's thread
        }
    }
}

HANDLE g_watchThread;
DWORD g_watchThreadId;
// Root searches run on the watcher's thread: diagnostics connected from a UI
// thread while it's creating windows, or while the process is still starting,
// can stay blind.
constexpr UINT kFindRootsMsg = WM_APP + 0x5F1;
std::atomic<bool> g_rootSearchWanted;

void RequestRootSearch() {
    g_rootSearchWanted = true;
    // Before the watcher has a queue the post fails; it checks the flag then.
    if (g_watchThreadId) {
        PostThreadMessageW(g_watchThreadId, kFindRootsMsg, 0, 0);
    }
}

// On the watcher's thread.
void SearchRootsWhenReady() {
    FILETIME created, exited, kernel, user, now;
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        GetSystemTimeAsFileTime(&now);
        ULONGLONG age = (((ULONGLONG)now.dwHighDateTime << 32 | now.dwLowDateTime) -
                         ((ULONGLONG)created.dwHighDateTime << 32 | created.dwLowDateTime)) /
                        10000;
        for (ULONGLONG waited = age; waited < 5000 && !g_unloading; waited += 100) {
            Sleep(100);
        }
    }
    if (!g_unloading) {
        FindIslandRoots();
    }
}

DWORD WINAPI WatchThread(LPVOID) {
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);  // a queue for posts and WM_QUIT
    DWORD pid = GetCurrentProcessId();
    HWINEVENTHOOK shown =
        SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, OnWindowShown, pid, 0, WINEVENT_OUTOFCONTEXT);
    // Start and Search are uncloaked rather than shown.
    HWINEVENTHOOK uncloaked = SetWinEventHook(EVENT_OBJECT_UNCLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr, OnWindowShown,
                                              pid, 0, WINEVENT_OUTOFCONTEXT);
    if (g_rootSearchWanted.exchange(false)) {
        SearchRootsWhenReady();
    }
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == kFindRootsMsg && !msg.hwnd) {
            if (g_rootSearchWanted.exchange(false)) {
                SearchRootsWhenReady();
            }
            continue;
        }
        DispatchMessageW(&msg);
    }
    if (shown) {
        UnhookWinEvent(shown);
    }
    if (uncloaked) {
        UnhookWinEvent(uncloaked);
    }
    return 0;
}

void StartWatcher() {
    g_watchThread = CreateThread(nullptr, 0, WatchThread, nullptr, 0, &g_watchThreadId);
}

void StopWatcher() {
    if (!g_watchThread) {
        return;
    }
    while (!PostThreadMessageW(g_watchThreadId, WM_QUIT, 0, 0) &&
           WaitForSingleObject(g_watchThread, 10) == WAIT_TIMEOUT) {
    }
    WaitForSingleObject(g_watchThread, INFINITE);
    CloseHandle(g_watchThread);
    g_watchThread = nullptr;
}

////////////////////////////////////////////////////////////////////////////////
// Hooks

// The thumbnails' island region, set by explorer: moved like the card.
int WINAPI SetWindowRgn_Hook(HWND h, HRGN rgn, BOOL redraw) {
    WCHAR cls[64];
    if (rgn && h && g_flush && !g_unloading && GetClassNameW(h, cls, ARRAYSIZE(cls)) &&
        _wcsicmp(cls, L"XamlExplorerHostIslandWindow") == 0) {
        if (int shift = RegionShiftFor(h)) {
            OffsetRgn(rgn, 0, shift);
        }
    }
    return SetWindowRgn_Original(h, rgn, redraw);
}

// explorer places the button menu's window (ShellExperienceHost's JumpViewUI
// thread) and its own context menus and tooltips (XAML windowed popups) with
// SetWindowPos: those go right onto the taskbar.
using SetWindowPos_t = decltype(&SetWindowPos);
SetWindowPos_t SetWindowPos_Original;
BOOL WINAPI SetWindowPos_Hook(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (!g_flush || g_unloading || (flags & SWP_NOMOVE) || !h || (GetWindowLongW(h, GWL_STYLE) & WS_CHILD)) {
        return SetWindowPos_Original(h, after, x, y, cx, cy, flags);
    }
    WCHAR cls[64];
    if (!GetClassNameW(h, cls, ARRAYSIZE(cls)) ||
        !(_wcsicmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
          (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0 &&
           ThreadName(GetWindowThreadProcessId(h, nullptr)) == L"JumpViewUI"))) {
        return SetWindowPos_Original(h, after, x, y, cx, cy, flags);
    }
    if (flags & SWP_NOSIZE) {
        RECT r;
        GetWindowRect(h, &r);
        cx = r.right - r.left;
        cy = r.bottom - r.top;
    }
    RECT target{x, y, x + cx, y + cy};
    bool bottom;
    LONG edge;
    if (GetTaskbarEdge(MonitorFromRect(&target, MONITOR_DEFAULTTONEAREST), &bottom, &edge) && bottom) {
        UINT dpi = GetDpiForWindow(h);
        LONG gap = edge - target.bottom;
        if (gap > 0 && gap <= MulDiv(32, dpi ? dpi : 96, 96)) {
            y += gap;
        }
    }
    return SetWindowPos_Original(h, after, x, y, cx, cy, flags);
}

// New windows: CoreWindows to attach to, islands to look in.
void OnWindowCreated(HWND h, LPCWSTR cls) {
    if (!h || !((ULONG_PTR)cls & ~(ULONG_PTR)0xFFFF) || g_unloading) {
        return;
    }
    if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0 &&
        (g_role == Role::Shell || g_role == Role::Start || g_role == Role::Search)) {
        AttachCoreWindowLater(h);
    } else if ((g_role == Role::Explorer && (_wcsicmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
                                             _wcsicmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
                                             _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0)) ||
               (g_role == Role::ShellHost && _wcsicmp(cls, L"ControlCenterWindow") == 0)) {
        // Not on this (UI) thread: on the watcher's.
        RequestRootSearch();
    }
}

using CreateWindowInBand_t = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU,
                                           HINSTANCE, PVOID, DWORD);
CreateWindowInBand_t CreateWindowInBand_Original;
HWND WINAPI CreateWindowInBand_Hook(DWORD exStyle, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int w,
                                    int h, HWND parent, HMENU menu, HINSTANCE inst, PVOID param, DWORD band) {
    HWND hWnd =
        CreateWindowInBand_Original(exStyle, cls, name, style, x, y, w, h, parent, menu, inst, param, band);
    OnWindowCreated(hWnd, cls);
    return hWnd;
}

using CreateWindowInBandEx_t = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU,
                                             HINSTANCE, PVOID, DWORD, DWORD);
CreateWindowInBandEx_t CreateWindowInBandEx_Original;
HWND WINAPI CreateWindowInBandEx_Hook(DWORD exStyle, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int w,
                                      int h, HWND parent, HMENU menu, HINSTANCE inst, PVOID param, DWORD band,
                                      DWORD typeFlags) {
    HWND hWnd = CreateWindowInBandEx_Original(exStyle, cls, name, style, x, y, w, h, parent, menu, inst, param,
                                              band, typeFlags);
    OnWindowCreated(hWnd, cls);
    return hWnd;
}

using CreateWindowExW_t = decltype(&CreateWindowExW);
CreateWindowExW_t CreateWindowExW_Original;
HWND WINAPI CreateWindowExW_Hook(DWORD exStyle, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int w, int h,
                                 HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    HWND hWnd = CreateWindowExW_Original(exStyle, cls, name, style, x, y, w, h, parent, menu, inst, param);
    if (!parent) {
        OnWindowCreated(hWnd, cls);
    }
    return hWnd;
}

// The XAML composition diagnostics corrupt the heap when several UI threads
// add visuals at once; they're skipped if DisableCompositionDiag reads 1,
// which is read once inside AdviseVisualTreeChange.
using RegOpenKeyExW_t = decltype(&RegOpenKeyExW);
RegOpenKeyExW_t RegOpenKeyExW_Original;
LSTATUS WINAPI RegOpenKeyExW_Hook(HKEY key, LPCWSTR sub, DWORD options, REGSAM sam, PHKEY result) {
    LSTATUS r = RegOpenKeyExW_Original(key, sub, options, sam, result);
    if (r == ERROR_SUCCESS || !g_reportCompositionDiagAsDisabled || key != HKEY_LOCAL_MACHINE || !sub ||
        _wcsicmp(sub, L"Software\\Microsoft\\XAML\\Debug") != 0) {
        return r;
    }
    return RegOpenKeyExW_Original(HKEY_LOCAL_MACHINE, L"Software\\Microsoft", options, sam, result);
}

using RegQueryValueExW_t = decltype(&RegQueryValueExW);
RegQueryValueExW_t RegQueryValueExW_Original;
LSTATUS WINAPI RegQueryValueExW_Hook(HKEY key, LPCWSTR name, LPDWORD reserved, LPDWORD type, LPBYTE data,
                                     LPDWORD size) {
    if (!g_reportCompositionDiagAsDisabled || !name || _wcsicmp(name, L"DisableCompositionDiag") != 0) {
        return RegQueryValueExW_Original(key, name, reserved, type, data, size);
    }
    if (type) {
        *type = REG_DWORD;
    }
    if (data && (!size || *size < sizeof(DWORD))) {
        if (size) {
            *size = sizeof(DWORD);
        }
        return ERROR_MORE_DATA;
    }
    if (data) {
        *(DWORD*)data = 1;
    }
    if (size) {
        *size = sizeof(DWORD);
    }
    return ERROR_SUCCESS;
}

////////////////////////////////////////////////////////////////////////////////
// Threads of this process with a window of a class

struct ClassThreads {
    PCWSTR cls;
    std::vector<HWND> windows;
};

BOOL CALLBACK CollectWindow(HWND h, LPARAM p) {
    auto* ct = (ClassThreads*)p;
    DWORD pid = 0;
    WCHAR cls[64];
    if (GetWindowThreadProcessId(h, &pid) && pid == GetCurrentProcessId() && GetClassNameW(h, cls, 64) &&
        _wcsicmp(cls, ct->cls) == 0) {
        ct->windows.push_back(h);
    }
    return TRUE;
}

std::vector<HWND> WindowsOfClass(PCWSTR cls) {
    ClassThreads ct{cls};
    // FindWindowEx also sees windows in z-order bands, which EnumWindows skips.
    for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, cls, nullptr));) {
        DWORD pid = 0;
        if (GetWindowThreadProcessId(h, &pid) && pid == GetCurrentProcessId()) {
            ct.windows.push_back(h);
        }
    }
    return ct.windows;
}

void UninitThread() {
    UnwatchMargins();
    UnwatchThumbs();
    RestoreIslandRegions();
    RestoreChanges();
    RestoreFlyoutCorners();
    auto* st = t_state;
    if (st) {
        t_state = nullptr;
        try {
            if (st->timer) {
                st->timer.Stop();
                st->timer.Tick(st->tick);
            }
            if (st->visibilityToken) {
                if (auto window = wux::Window::Current()) {
                    window.VisibilityChanged(st->visibilityToken);
                }
            }
            for (auto& r : st->roots) {
                for (auto& [weak, token] : r.callbacks) {
                    if (auto obj = weak.get()) {
                        obj.UnregisterPropertyChangedCallback(wuxc::ContentControl::ContentProperty(), token);
                    }
                }
                if (auto e = r.sizeElement.get()) {
                    e.SizeChanged(r.sizeToken);
                }
            }
            for (auto& p : st->popups) {
                if (auto popup = p.popup.get()) {
                    popup.UnregisterPropertyChangedCallback(wuxc::Primitives::Popup::VerticalOffsetProperty(),
                                                            p.token);
                }
            }
        } catch (...) {
        }
        if (st->popupHook) {
            UnhookWinEvent(st->popupHook);
        }
        delete st;
    }
    DrainReleases();
    StopReleaseTimer();
}

////////////////////////////////////////////////////////////////////////////////
// Windhawk entry points

BOOL Wh_ModInit() {
    LoadSettings();

    WCHAR exe[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    PCWSTR name = len ? wcsrchr(exe, L'\\') : nullptr;
    name = name ? name + 1 : L"";
    if (_wcsicmp(name, L"explorer.exe") == 0) {
        g_role = Role::Explorer;
    } else if (_wcsicmp(name, L"ShellExperienceHost.exe") == 0) {
        g_role = Role::Shell;
    } else if (_wcsicmp(name, L"StartMenuExperienceHost.exe") == 0) {
        g_role = Role::Start;
    } else if (_wcsicmp(name, L"SearchHost.exe") == 0) {
        g_role = Role::Search;
    } else if (_wcsicmp(name, L"ShellHost.exe") == 0) {
        g_role = Role::ShellHost;
    } else {
        return TRUE;
    }

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (void* p = (void*)GetProcAddress(user32, "CreateWindowInBand")) {
        Wh_SetFunctionHook(p, (void*)CreateWindowInBand_Hook, (void**)&CreateWindowInBand_Original);
    }
    if (void* p = (void*)GetProcAddress(user32, "CreateWindowInBandEx")) {
        Wh_SetFunctionHook(p, (void*)CreateWindowInBandEx_Hook, (void**)&CreateWindowInBandEx_Original);
    }
    if (g_role == Role::Explorer || g_role == Role::ShellHost) {
        Wh_SetFunctionHook((void*)CreateWindowExW, (void*)CreateWindowExW_Hook, (void**)&CreateWindowExW_Original);
        HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll");
        if (void* p = (void*)GetProcAddress(kernelBase, "RegOpenKeyExW")) {
            Wh_SetFunctionHook(p, (void*)RegOpenKeyExW_Hook, (void**)&RegOpenKeyExW_Original);
        }
        if (void* p = (void*)GetProcAddress(kernelBase, "RegQueryValueExW")) {
            Wh_SetFunctionHook(p, (void*)RegQueryValueExW_Hook, (void**)&RegQueryValueExW_Original);
        }
    }
    if (g_role == Role::Explorer) {
        Wh_SetFunctionHook((void*)SetWindowPos, (void*)SetWindowPos_Hook, (void**)&SetWindowPos_Original);
        Wh_SetFunctionHook((void*)SetWindowRgn, (void*)SetWindowRgn_Hook, (void**)&SetWindowRgn_Original);
    }
    if (HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        if (void* p = (void*)GetProcAddress(dwm, "DwmSetWindowAttribute")) {
            Wh_SetFunctionHook(p, (void*)DwmSetWindowAttribute_Hook, (void**)&DwmSetWindowAttribute_Original);
        }
    }
    return TRUE;
}

void SquareWinUIEverywhere() {
    for (DWORD tid : WinUIThreads()) {
        if (!IsWinUIThreadSquared(tid)) {
            RunOnThread(tid, SquareWinUIMenus);
        }
    }
}

// Threads that ended took their copy with them.
void RestoreWinUIEverywhere() {
    AcquireSRWLockShared(&g_winuiLock);
    auto threads = g_winuiThreads;
    ReleaseSRWLockShared(&g_winuiLock);
    for (DWORD tid : threads) {
        RunOnThread(tid, RestoreWinUIMenus);
    }
    // Any left had no window to reach them by: forget them.
    AcquireSRWLockExclusive(&g_winuiLock);
    g_winuiThreads.clear();
    ReleaseSRWLockExclusive(&g_winuiLock);
}

#ifdef WH_TEST
// Test builds run next to the installed mod: it puts its changes back and
// stops acting, so only the build under test does anything.
void SilenceInstalledCopy() {
    HMODULE mods[512];
    DWORD bytes = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &bytes)) {
        return;
    }
    for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < ARRAYSIZE(mods); i++) {
        WCHAR name[MAX_PATH];
        if (mods[i] == ThisModule() || !GetModuleBaseNameW(GetCurrentProcess(), mods[i], name, MAX_PATH) ||
            !wcsstr(name, L"local@sharp-and-flush_")) {
            continue;
        }
        auto unloading = (std::atomic<bool>*)GetProcAddress(mods[i], "g_unloading");
        auto threads = (std::vector<DWORD>*)GetProcAddress(mods[i], "g_threads");
        auto uninitThread = (void (*)())GetProcAddress(mods[i], "_Z12UninitThreadv");
        auto stopWatcher = (void (*)())GetProcAddress(mods[i], "_Z11StopWatcherv");
        auto restoreWinUI = (void (*)())GetProcAddress(mods[i], "_Z22RestoreWinUIEverywherev");
        auto removeLaterHooks = (void (*)())GetProcAddress(mods[i], "_Z16RemoveLaterHooksv");
        if (!unloading || *unloading) {
            continue;
        }
        *unloading = true;
        if (stopWatcher) {
            stopWatcher();
        }
        if (removeLaterHooks) {
            removeLaterHooks();
        }
        if (restoreWinUI) {
            restoreWinUI();
        }
        if (threads && uninitThread) {
            auto copy = *threads;
            for (DWORD tid : copy) {
                RunOnThread(tid, uninitThread);
            }
        }
        Wh_Log(L"Silenced the installed %s", name);
    }
}
#endif

void Wh_ModAfterInit() {
    if (g_role == Role::Other) {
        return;
    }
#ifdef WH_TEST
    SilenceInstalledCopy();
#endif
    StartWatcher();
    if (g_role == Role::Shell || g_role == Role::Start || g_role == Role::Search) {
        for (HWND h : WindowsOfClass(L"Windows.UI.Core.CoreWindow")) {
            RunOnThread(GetWindowThreadProcessId(h, nullptr), AttachCoreWindowThread);
        }
    } else if (g_role == Role::Explorer || g_role == Role::ShellHost) {
        if (GetModuleHandleW(L"Windows.UI.Xaml.dll")) {
            RequestRootSearch();
        }
        if (g_role == Role::Explorer) {
#ifdef WH_TEST
            // settings.ini noInitSquare=1: leave it to the watcher, as at a
            // fresh explorer start.
            if (!Wh_GetIntSetting(L"noInitSquare"))
#endif
                SquareWinUIEverywhere();
        }
    }
}

void Wh_ModBeforeUninit() {
    g_unloading = true;
}

void Wh_ModUninit() {
    g_unloading = true;
    StopWatcher();
    RemoveLaterHooks();
    if (g_role == Role::Explorer) {
        RestoreWinUIEverywhere();
    }
    // Let a diagnostics request finish (it checks g_unloading), then switch off.
    AcquireSRWLockExclusive(&g_diagLock);
    HANDLE thread = g_diagThread;
    g_diagThread = nullptr;
    ReleaseSRWLockExclusive(&g_diagLock);
    if (thread) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    if (auto w = GetWatcher(); w && g_diagAdvised.exchange(false)) {
        w->Unadvise();
    }

    // Each UI thread puts back what it changed and drops its callbacks.
    AcquireSRWLockShared(&g_threadsLock);
    auto threads = g_threads;
    ReleaseSRWLockShared(&g_threadsLock);
    bool stay = false;
    for (DWORD tid : threads) {
        if (!RunOnThread(tid, UninitThread, 15000) && ThreadAlive(tid)) {
            stay = true;
        }
    }
    if (stay) {
        StayLoaded();
    }

    AcquireSRWLockExclusive(&g_watcherLock);
    g_watcher = nullptr;
    ReleaseSRWLockExclusive(&g_watcherLock);
    g_site = nullptr;
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    if (g_role == Role::Explorer) {
        if (g_sharp && g_menus) {
            SquareWinUIEverywhere();
        } else {
            RestoreWinUIEverywhere();
        }
    }
    // Back to Windows' look, then the new settings on top.
    AcquireSRWLockShared(&g_threadsLock);
    auto threads = g_threads;
    ReleaseSRWLockShared(&g_threadsLock);
    for (DWORD tid : threads) {
        RunOnThread(tid, [] {
            if (!g_flush) {
                t_thumbShift = 0;
                RestoreIslandRegions();
            }
            RestoreChanges();
            RestoreFlyoutCorners();
            // The taskbar's thread squares its menus again if that's on.
            if (auto* st = t_state; st && g_sharp &&
                                    std::any_of(st->roots.begin(), st->roots.end(), [](AttachedRoot const& r) {
                                        return r.kind == RootKind::Taskbar && r.element.get();
                                    })) {
                SquareFlyoutsFromStart();
            }
            Schedule();
        });
    }
}
