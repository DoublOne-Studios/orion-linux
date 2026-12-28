#include "command_bar.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <glib/gi18n.h>

#if defined(ENABLE_WEBKIT) && ENABLE_WEBKIT
#include <webkit/webkit.h>
#endif

#include <common/src/log.h>
#include <common/src/uri.h>
#include <core/core_api.h>

#include "app.h"
#include "util/action_util.h"
#include "util/command_bar_search.h"
#include "util/design_util.h"
#include "util/favicon_util.h"
#include "util/ref_util.h"
#include "util/search_engines.h"
#include "util/url_or_search_detector.h"
#include "window/main_window/main_window.h"
#include "window/orion_webview_tabview_widgets/orion_webview_tab_container.h"
#include "window/orion_webview_tabview_widgets/orion_webview_tab_content.h"
#include "window/orion_webview_tabview_widgets/orion_webview_tab_view.h"
#include "window/set_default_search_engine_dialog.h"

namespace {

using namespace orion::command_bar;

constexpr int k_history_limit = 2000;
constexpr int k_debounce_ms = 60;
constexpr auto k_library_max_age = std::chrono::seconds(30);
constexpr int k_max_card_top = 128;
constexpr int k_min_card_top = 16;

// Tabs are looked up again by id when chosen: the tab may have closed while the bar was open
struct TabTarget {
    orion::WindowId window_id{0};
    orion::TabId tab_id{0};
};

struct RowEntry {
    Candidate candidate;
    std::string hint;
    GtkListBoxRow* row = nullptr;
    GtkLabel* title_label = nullptr;
    GtkLabel* detail_label = nullptr;
    GtkLabel* hint_label = nullptr;
    GtkWidget* badge_box = nullptr;
    GtkLabel* badge_initial_label = nullptr;
    GtkImage* badge_image = nullptr;
};

struct LibraryCache {
    orion::ProfileId profile_id{0};
    std::chrono::steady_clock::time_point loaded_at{};
    std::vector<Candidate> history;
    std::vector<Candidate> bookmarks;
    bool valid = false;
};

struct CommandBarState {
    bool is_open = false;
    bool new_tab_mode = true;
    bool setting_text = false;
    std::optional<Kind> scope;
    std::string query;

    std::vector<Candidate> tabs;
    std::vector<Candidate> actions;
    std::vector<Candidate> history;
    std::vector<Candidate> bookmarks;
    orion::TabId active_tab_id{0};
    std::unordered_map<uint64_t, TabTarget> tab_targets;
    std::unordered_map<uint64_t, orion::gtk::GObjectPtr> tab_icons; // GIcon, owned

    std::vector<GroupResult> groups;
    std::vector<RowEntry> rows;
    int selected_index = -1;

    guint debounce_source = 0;
    guint64 session_generation = 0;

    LibraryCache library_cache;
    std::unordered_map<std::string, orion::gtk::GObjectPtr> favicon_cache;

    orion::gtk::WeakRefWrapper restore_focus_widget;
};

} // namespace

struct _CommandBar {
    AdwBin parent_instance;

    GtkBox* scrim;
    AdwClamp* card_clamp;
    GtkBox* card;
    GtkLabel* scope_chip;
    GtkEntry* search_entry;
    GtkButton* esc_chip;
    GtkSeparator* results_divider;
    GtkScrolledWindow* results_scroll;
    GtkListBox* results_list;
    GtkLabel* enter_hint_label;
    GtkLabel* alternate_hint_label;

    CommandBarState* state;
};

G_DEFINE_TYPE(CommandBar, command_bar, ADW_TYPE_BIN)

// Forward declarations
static void command_bar_rebuild(CommandBar* self, bool keep_selection);
static void command_bar_select_index(CommandBar* self, int index, bool scroll);
static void command_bar_update_chrome(CommandBar* self);
static void command_bar_dismiss(CommandBar* self);
static void command_bar_invoke_entry(CommandBar* self, const RowEntry& entry, bool alternate);

static std::string
trim_copy(const std::string& s)
{
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) b++;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
    return s.substr(b, e - b);
}

static bool
is_blank_url(const std::string& url)
{
    return url.empty() || url == "about:blank" || orion::design::is_new_tab_url(url);
}

static bool
opens_in_new_tab_for(const CommandBarState* state, const Candidate& c, bool alternate)
{
    bool is_url_action = c.action == Action::open_address || c.action == Action::search_web;
    if (c.kind != Kind::history && c.kind != Kind::bookmark && !is_url_action) {
        return false;
    }
    return state->new_tab_mode ? !alternate : alternate;
}

static std::string
hint_for_candidate(const CommandBarState* state, const Candidate& c)
{
    if (c.kind == Kind::tab) return _("Switch to tab");
    if (c.kind == Kind::history || c.kind == Kind::bookmark ||
        c.action == Action::open_address || c.action == Action::search_web) {
        return state->new_tab_mode ? _("Open in new tab") : _("Open");
    }
    return _("Run");
}

static std::string
format_bookmark_location(const orion::BookmarkDto& bookmark,
    const std::unordered_map<int64_t, orion::BookmarkFolderDto>& folders)
{
    if (bookmark.parent_folder_id.value != 0) {
        auto it = folders.find(bookmark.parent_folder_id.value);
        if (it != folders.end()) {
            const orion::BookmarkFolderDto& folder = it->second;
            if (folder.type == orion::BookmarkFolderType::favorites) {
                return _("Favorites");
            }
            if (folder.type == orion::BookmarkFolderType::bookmarks_bar) {
                return _("Bookmarks");
            }
            if (!folder.name.empty()) {
                return std::string(_("Bookmarks")) + " \xE2\x80\xBA " + folder.name;
            }
        }
    }
    std::string host = orion::design::host_of(bookmark.address);
    return host.empty() ? display_url(bookmark.address) : host;
}

static void
clear_list_box(GtkListBox* list)
{
    GtkWidget* child = gtk_widget_get_first_child(GTK_WIDGET(list));
    while (child) {
        GtkWidget* next = gtk_widget_get_next_sibling(child);
        gtk_list_box_remove(list, child);
        child = next;
    }
}

static void
stop_debounce(CommandBar* self)
{
    if (self->state->debounce_source != 0) {
        g_source_remove(self->state->debounce_source);
        self->state->debounce_source = 0;
    }
}

static void
flush_query(CommandBar* self)
{
    if (self->state->debounce_source != 0) {
        stop_debounce(self);
        std::string text = gtk_editable_get_text(GTK_EDITABLE(self->search_entry));
        if (text != self->state->query) {
            self->state->query = std::move(text);
            command_bar_rebuild(self, false);
        }
    }
}

static void
focus_active_page(MainWindow* win)
{
    if (!win) return;
    OrionWebviewTabContent* content = main_window_get_current_tab_content(win);
    if (!content) return;
#if defined(ENABLE_WEBKIT) && ENABLE_WEBKIT
    if (WebKitWebView* webview = orion_webview_tab_content_get_webview(content)) {
        gtk_widget_grab_focus(GTK_WIDGET(webview));
        return;
    }
#endif
    gtk_widget_grab_focus(GTK_WIDGET(content));
}

static void
set_row_favicon(const RowEntry& entry, GIcon* icon)
{
    if (!entry.badge_box || !entry.badge_image || !entry.badge_initial_label) return;
    if (icon) {
        gtk_image_set_from_gicon(entry.badge_image, icon);
        gtk_widget_set_visible(GTK_WIDGET(entry.badge_image), TRUE);
        gtk_widget_set_visible(GTK_WIDGET(entry.badge_initial_label), FALSE);
        gtk_widget_add_css_class(GTK_WIDGET(entry.badge_box), "has-favicon");
    } else {
        gtk_widget_set_visible(GTK_WIDGET(entry.badge_image), FALSE);
        gtk_widget_set_visible(GTK_WIDGET(entry.badge_initial_label), TRUE);
        gtk_widget_remove_css_class(GTK_WIDGET(entry.badge_box), "has-favicon");
    }
}

static void
queue_favicons(CommandBar* self)
{
    MainWindow* win = orion::gtk::get_root_main_window(GTK_WIDGET(self));
    if (!win) return;

    orion::gtk::WeakRefWrapper bar_weak(G_OBJECT(self));
    guint64 generation = self->state->session_generation;

    for (const RowEntry& entry : self->state->rows) {
        if (entry.candidate.kind == Kind::tab) {
            auto it = self->state->tab_icons.find(entry.candidate.tag);
            if (it != self->state->tab_icons.end() && it->second) {
                set_row_favicon(entry, G_ICON(it->second.get()));
            }
            continue;
        }
        if ((entry.candidate.kind == Kind::history || entry.candidate.kind == Kind::bookmark) &&
            !entry.candidate.url.empty()) {
            std::string url = entry.candidate.url;
            orion::gtk::load_favicon_for_url(ORION_WINDOW(win), url,
                [bar_weak, generation, url](GIcon* icon) {
                    if (!icon) return;
                    auto bar_obj = bar_weak.lock();
                    if (!bar_obj) return;
                    CommandBar* self = APP_COMMAND_BAR(bar_obj.get());
                    if (!self->state->is_open || self->state->session_generation != generation) return;

                    for (const RowEntry& row_entry : self->state->rows) {
                        if ((row_entry.candidate.kind == Kind::history || row_entry.candidate.kind == Kind::bookmark) &&
                            row_entry.candidate.url == url) {
                            set_row_favicon(row_entry, icon);
                        }
                    }
                });
        }
    }
}

static GtkWidget*
build_group_header_row(Kind kind)
{
    GtkWidget* row = gtk_list_box_row_new();
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_widget_set_focusable(row, FALSE);
    gtk_widget_add_css_class(row, "orion-command-bar-group-header");

    std::string text = group_name(kind);
    GtkWidget* label = gtk_label_new(text.c_str());
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_widget_add_css_class(label, "orion-command-bar-group-label");
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), label);
    return row;
}

static RowEntry
build_result_row(CommandBar* self, const Candidate& candidate)
{
    RowEntry entry;
    entry.candidate = candidate;
    entry.hint = hint_for_candidate(self->state, candidate);

    GtkWidget* row = gtk_list_box_row_new();
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_widget_set_focusable(row, FALSE);
    gtk_widget_add_css_class(row, "orion-command-bar-row");
    entry.row = GTK_LIST_BOX_ROW(row);

    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 11);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_halign(box, GTK_ALIGN_FILL);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(box, "orion-command-bar-row-box");

    // Leading icon slot (20x20) — must not hexpand so rows stay left-aligned
    GtkWidget* leading = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_size_request(leading, 20, 20);
    gtk_widget_set_hexpand(leading, FALSE);
    gtk_widget_set_halign(leading, GTK_ALIGN_START);
    gtk_widget_set_valign(leading, GTK_ALIGN_CENTER);

    bool uses_site_badge = candidate.kind == Kind::tab ||
        candidate.kind == Kind::history ||
        candidate.kind == Kind::bookmark;

    if (uses_site_badge) {
        GtkWidget* badge = gtk_overlay_new();
        gtk_widget_set_size_request(badge, 20, 20);
        gtk_widget_set_hexpand(badge, FALSE);
        gtk_widget_set_halign(badge, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(badge, "orion-command-bar-badge");
        gtk_widget_add_css_class(badge, orion::design::badge_css_class(candidate.url, candidate.title).c_str());

        std::string initial = orion::design::badge_initial(candidate.title, candidate.url);
        GtkWidget* initial_label = gtk_label_new(initial.c_str());
        gtk_widget_set_halign(initial_label, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(initial_label, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(initial_label, "orion-command-bar-badge-initial");

        GtkWidget* image = gtk_image_new();
        gtk_image_set_pixel_size(GTK_IMAGE(image), 16);
        gtk_widget_set_halign(image, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(image, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(image, FALSE);

        gtk_overlay_set_child(GTK_OVERLAY(badge), initial_label);
        gtk_overlay_add_overlay(GTK_OVERLAY(badge), image);
        gtk_box_append(GTK_BOX(leading), badge);

        entry.badge_box = badge;
        entry.badge_initial_label = GTK_LABEL(initial_label);
        entry.badge_image = GTK_IMAGE(image);
    } else if (candidate.dot_color >= 0) {
        GtkWidget* dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_set_size_request(dot, 8, 8);
        gtk_widget_set_halign(dot, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(dot, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(dot, "orion-command-bar-space-dot");
        gtk_widget_add_css_class(dot, orion::design::space_css_class(static_cast<int64_t>(candidate.tag)).c_str());
        gtk_box_append(GTK_BOX(leading), dot);
    } else {
        const char* icon_name = candidate.icon_name.empty() ? "ph-sparkle-symbolic" : candidate.icon_name.c_str();
        GtkWidget* icon = gtk_image_new_from_icon_name(icon_name);
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 15);
        gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(icon, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(icon, "orion-command-bar-action-icon");
        gtk_box_append(GTK_BOX(leading), icon);
    }

    gtk_box_append(GTK_BOX(box), leading);

    // Title
    std::string title_text = candidate.title.empty() ? display_url(candidate.url) : candidate.title;
    GtkWidget* title_label = gtk_label_new(title_text.c_str());
    gtk_label_set_xalign(GTK_LABEL(title_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(title_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(title_label), 42);
    gtk_widget_set_valign(title_label, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(title_label, "orion-command-bar-row-title");
    gtk_box_append(GTK_BOX(box), title_label);
    entry.title_label = GTK_LABEL(title_label);

    // Subtitle
    std::string subtitle_text;
    if (uses_site_badge) {
        subtitle_text = candidate.subtitle.empty() ? display_url(candidate.url) : candidate.subtitle;
    } else {
        subtitle_text = candidate.subtitle;
    }
    GtkWidget* subtitle_label = gtk_label_new(subtitle_text.c_str());
    gtk_label_set_xalign(GTK_LABEL(subtitle_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(subtitle_label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(subtitle_label, TRUE);
    gtk_widget_set_valign(subtitle_label, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(subtitle_label, "orion-command-bar-row-subtitle");
    gtk_box_append(GTK_BOX(box), subtitle_label);

    // Detail (shown when not selected)
    GtkWidget* detail_label = gtk_label_new(candidate.detail.c_str());
    gtk_label_set_xalign(GTK_LABEL(detail_label), 1.0f);
    gtk_widget_set_valign(detail_label, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(detail_label, !candidate.detail.empty());
    gtk_widget_add_css_class(detail_label, "orion-command-bar-row-detail");
    gtk_box_append(GTK_BOX(box), detail_label);
    entry.detail_label = GTK_LABEL(detail_label);

    // Enter hint (shown when selected)
    std::string hint_with_arrow = entry.hint + " \xE2\x86\xB5";
    GtkWidget* hint_label = gtk_label_new(hint_with_arrow.c_str());
    gtk_label_set_xalign(GTK_LABEL(hint_label), 1.0f);
    gtk_widget_set_valign(hint_label, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(hint_label, FALSE);
    gtk_widget_add_css_class(hint_label, "orion-command-bar-row-hint");
    gtk_box_append(GTK_BOX(box), hint_label);
    entry.hint_label = GTK_LABEL(hint_label);

    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
    return entry;
}

static void
scroll_row_into_view(CommandBar* self, GtkListBoxRow* row)
{
    if (!row || !self->results_scroll) return;
    GtkAdjustment* vadj = gtk_scrolled_window_get_vadjustment(self->results_scroll);
    if (!vadj) return;

    graphene_rect_t bounds;
    if (!gtk_widget_compute_bounds(GTK_WIDGET(row), GTK_WIDGET(self->results_list), &bounds)) {
        return;
    }

    double top = bounds.origin.y;
    double bottom = bounds.origin.y + bounds.size.height;
    double view_top = gtk_adjustment_get_value(vadj);
    double page = gtk_adjustment_get_page_size(vadj);
    if (page <= 0.0) return;

    if (top < view_top) {
        gtk_adjustment_set_value(vadj, top);
    } else if (bottom > view_top + page) {
        gtk_adjustment_set_value(vadj, bottom - page);
    }
}

static void
apply_row_selection_visual(const RowEntry& entry, bool selected)
{
    if (!entry.row) return;
    if (selected) {
        gtk_widget_add_css_class(GTK_WIDGET(entry.row), "selected");
        if (entry.detail_label) gtk_widget_set_visible(GTK_WIDGET(entry.detail_label), FALSE);
        if (entry.hint_label) gtk_widget_set_visible(GTK_WIDGET(entry.hint_label), TRUE);
    } else {
        gtk_widget_remove_css_class(GTK_WIDGET(entry.row), "selected");
        if (entry.detail_label) gtk_widget_set_visible(GTK_WIDGET(entry.detail_label), !entry.candidate.detail.empty());
        if (entry.hint_label) gtk_widget_set_visible(GTK_WIDGET(entry.hint_label), FALSE);
    }
}

static void
command_bar_select_index(CommandBar* self, int index, bool scroll)
{
    int count = static_cast<int>(self->state->rows.size());
    if (count == 0) {
        self->state->selected_index = -1;
        return;
    }
    int clamped = std::clamp(index, 0, count - 1);
    if (self->state->selected_index >= 0 && self->state->selected_index < count) {
        apply_row_selection_visual(self->state->rows[self->state->selected_index], false);
    }
    self->state->selected_index = clamped;
    apply_row_selection_visual(self->state->rows[clamped], true);
    if (scroll) {
        scroll_row_into_view(self, self->state->rows[clamped].row);
    }
}

static void
move_selection(CommandBar* self, int delta, bool wrap)
{
    int count = static_cast<int>(self->state->rows.size());
    if (count == 0) return;
    int idx = self->state->selected_index;
    if (wrap) {
        idx = idx < 0
            ? (delta > 0 ? 0 : count - 1)
            : (((idx + delta) % count) + count) % count;
    } else {
        idx = idx < 0 ? 0 : std::clamp(idx + delta, 0, count - 1);
    }
    command_bar_select_index(self, idx, true);
}

static RankOptions
make_rank_options(const CommandBarState* state, std::optional<Kind> scope_override = std::nullopt, bool use_override = false)
{
    RankOptions opts;
    opts.new_tab_mode = state->new_tab_mode;
    opts.active_tab = static_cast<uint64_t>(state->active_tab_id.value);
    opts.scope = use_override ? scope_override : state->scope;
    opts.resolve_address = [](const std::string& q) -> std::optional<std::string> {
        std::string trimmed = trim_copy(q);
        if (trimmed.empty() || !orion::is_probably_url(trimmed)) {
            return std::nullopt;
        }
        return orion::Uri::parse_user_input(trimmed.c_str()).uri();
    };
    return opts;
}

static bool
same_candidate(const Candidate& a, const Candidate& b)
{
    return a.kind == b.kind && a.action == b.action && a.tag == b.tag &&
        a.url == b.url && a.title == b.title;
}

static void
command_bar_rebuild(CommandBar* self, bool keep_selection)
{
    std::optional<Candidate> previous;
    if (keep_selection && self->state->selected_index >= 0 &&
        self->state->selected_index < static_cast<int>(self->state->rows.size())) {
        previous = self->state->rows[self->state->selected_index].candidate;
    }

    RankOptions opts = make_rank_options(self->state);
    self->state->groups = rank(
        self->state->query,
        self->state->tabs,
        self->state->history,
        self->state->bookmarks,
        self->state->actions,
        opts);

    clear_list_box(self->results_list);
    self->state->rows.clear();
    self->state->selected_index = -1;

    for (const GroupResult& group : self->state->groups) {
        gtk_list_box_append(self->results_list, build_group_header_row(group.kind));
        for (const Match& m : group.matches) {
            RowEntry entry = build_result_row(self, m.candidate);
            gtk_list_box_append(self->results_list, GTK_WIDGET(entry.row));
            self->state->rows.push_back(std::move(entry));
        }
    }

    bool any = !self->state->rows.empty();
    gtk_widget_set_visible(GTK_WIDGET(self->results_scroll), any);
    gtk_widget_set_visible(GTK_WIDGET(self->results_divider), any);

    if (any) {
        int next_idx = 0;
        if (previous) {
            for (int i = 0; i < static_cast<int>(self->state->rows.size()); i++) {
                if (same_candidate(self->state->rows[i].candidate, *previous)) {
                    next_idx = i;
                    break;
                }
            }
        }
        command_bar_select_index(self, next_idx, false);
        queue_favicons(self);
    }
}

static void
command_bar_update_chrome(CommandBar* self)
{
    if (self->state->new_tab_mode) {
        gtk_label_set_text(self->enter_hint_label, _("\xE2\x86\xB5 to open in new tab"));
        gtk_label_set_text(self->alternate_hint_label, _("Ctrl+\xE2\x86\xB5 open here"));
    } else {
        gtk_label_set_text(self->enter_hint_label, _("\xE2\x86\xB5 to open"));
        gtk_label_set_text(self->alternate_hint_label, _("Ctrl+\xE2\x86\xB5 open in new tab"));
    }

    if (self->state->scope) {
        std::string scope_text = group_name(*self->state->scope);
        gtk_label_set_text(self->scope_chip, scope_text.c_str());
        gtk_widget_set_visible(GTK_WIDGET(self->scope_chip), TRUE);
    } else {
        gtk_widget_set_visible(GTK_WIDGET(self->scope_chip), FALSE);
    }

    // Update hints on existing rows without full rebuild when only mode changes
    for (RowEntry& entry : self->state->rows) {
        entry.hint = hint_for_candidate(self->state, entry.candidate);
        if (entry.hint_label) {
            std::string hint_with_arrow = entry.hint + " \xE2\x86\xB5";
            gtk_label_set_text(entry.hint_label, hint_with_arrow.c_str());
        }
    }
}

static void
set_scope(CommandBar* self, std::optional<Kind> scope)
{
    if (self->state->scope == scope) return;
    self->state->scope = scope;
    command_bar_update_chrome(self);
    command_bar_rebuild(self, false);
}

static void
cycle_scope(CommandBar* self, bool forward)
{
    std::vector<std::optional<Kind>> stops{std::nullopt};
    RankOptions opts = make_rank_options(self->state, std::nullopt, true);
    std::vector<GroupResult> all = rank(
        self->state->query,
        self->state->tabs,
        self->state->history,
        self->state->bookmarks,
        self->state->actions,
        opts);

    constexpr std::array<Kind, 4> all_kinds{Kind::tab, Kind::history, Kind::bookmark, Kind::action};
    for (Kind kind : all_kinds) {
        bool has_kind = std::any_of(all.begin(), all.end(),
            [kind](const GroupResult& g) { return g.kind == kind && !g.matches.empty(); });
        if (has_kind) stops.push_back(kind);
    }

    auto it = std::find(stops.begin(), stops.end(), self->state->scope);
    int idx = (it == stops.end()) ? 0 : static_cast<int>(it - stops.begin());
    int count = static_cast<int>(stops.size());
    idx = (idx + (forward ? 1 : -1) + count) % count;
    set_scope(self, stops[idx]);
}

static void
build_tabs_for_window(CommandBar* self, MainWindow* win)
{
    self->state->tabs.clear();
    self->state->tab_targets.clear();
    self->state->tab_icons.clear();
    self->state->active_tab_id = main_window_get_current_tab_id(win);

    orion::WindowId active_wid = main_window_get_window_id(win);
    const auto& tab_view_map = main_window_get_tab_view_map(win);

    // Active window first, then other loaded spaces
    std::vector<std::pair<orion::WindowId, OrionWebviewTabView*>> ordered;
    if (auto it = tab_view_map.find(active_wid); it != tab_view_map.end()) {
        ordered.push_back(*it);
    }
    for (const auto& [wid, tv] : tab_view_map) {
        if (wid != active_wid) {
            ordered.push_back({wid, tv});
        }
    }

    for (const auto& [wid, tab_view] : ordered) {
        if (!tab_view) continue;
        AdwTabView* actual = orion_webview_tab_view_get_actual_view(tab_view);
        if (!actual) continue;
        int n_pages = adw_tab_view_get_n_pages(actual);
        for (int i = 0; i < n_pages; i++) {
            AdwTabPage* page = adw_tab_view_get_nth_page(actual, i);
            if (!page) continue;
            OrionWebviewTabContainer* container = ORION_WEBVIEW_TAB_CONTAINER(adw_tab_page_get_child(page));
            if (!container) continue;

            orion::TabId tid = orion_webview_tab_container_get_id(container);
            uint64_t tag = static_cast<uint64_t>(tid.value);
            std::string title = orion_webview_tab_container_get_title(container);
            std::string uri = orion_webview_tab_container_get_uri(container).uri();
            GIcon* icon = orion_webview_tab_container_get_icon(container); // transfer full

            Candidate c;
            c.kind = Kind::tab;
            c.title = title.empty() ? (is_blank_url(uri) ? std::string(_("New Tab")) : display_url(uri)) : title;
            c.url = uri;
            c.tag = tag;
            if (is_blank_url(uri)) {
                c.subtitle = _("Start page");
            }
            self->state->tabs.push_back(std::move(c));
            self->state->tab_targets[tag] = TabTarget{wid, tid};
            if (icon) {
                self->state->tab_icons[tag] = orion::gtk::GObjectPtr(G_OBJECT(icon));
            }
        }
    }
}

static std::vector<Candidate>
build_base_actions(MainWindow* win)
{
    auto make_action = [](Action id, const char* title, const char* icon, const char* keywords, const char* detail) {
        Candidate c;
        c.kind = Kind::action;
        c.action = id;
        c.title = title;
        c.icon_name = icon;
        c.keywords = keywords;
        c.detail = detail;
        return c;
    };

    gboolean sidebar_shown = orion::gtk::get_boolean_action_state(G_ACTION_MAP(win), "toggle-sidebar");

    return {
        make_action(Action::new_tab, _("New tab"), "ph-plus-symbolic", "open blank start page", ""),
        make_action(Action::reopen_closed_tab, _("Reopen closed tab"), "ph-clock-counter-clockwise-symbolic", "undo restore last", "Ctrl+Shift+T"),
        make_action(Action::settings, _("Settings"), "ph-gear-symbolic", "preferences options", "Ctrl+,"),
        make_action(Action::downloads, _("Downloads"), "ph-download-simple-symbolic", "files", ""),
        make_action(Action::history, _("History"), "ph-clock-counter-clockwise-symbolic", "library visited", "Ctrl+Y"),
        make_action(Action::toggle_sidebar, sidebar_shown ? _("Hide sidebar") : _("Show sidebar"),
            "ph-sidebar-symbolic", "toggle sidebar panel tabs", "Ctrl+Alt+S"),
        make_action(Action::tab_overview, _("Tab overview"), "ph-squares-four-symbolic", "all tabs grid", ""),
        make_action(Action::add_bookmark, _("Bookmark this page"), "ph-star-symbolic", "add star favorite save", "Ctrl+D"),
        make_action(Action::find_in_page, _("Find in page"), "ph-magnifying-glass-symbolic", "search text", "Ctrl+F"),
        make_action(Action::new_window, _("New window"), "ph-app-window-symbolic", "open", "Ctrl+N"),
    };
}

static void
append_space_actions_async(CommandBar* self, MainWindow* win, guint64 generation)
{
    orion::ProfileId profile_id = main_window_get_current_profile_id(win);
    orion::WindowId active_wid = main_window_get_window_id(win);
    bool is_private = main_window_get_private_mode(win) == orion::PrivateMode::yes;
    orion::gtk::WeakRefWrapper bar_weak(G_OBJECT(self));

    global_core_api->get_window_ids({.profile_id = profile_id},
        [bar_weak, generation, active_wid, is_private](orion::GetWindowIdsReply ids_reply) {
            if (ids_reply.err || ids_reply.ids.empty()) return;
            global_core_api->get_windows(ids_reply.ids,
                [bar_weak, generation, active_wid, is_private](orion::GetWindowsReply reply) {
                    if (reply.err) return;
                    auto bar_obj = bar_weak.lock();
                    if (!bar_obj) return;
                    CommandBar* self = APP_COMMAND_BAR(bar_obj.get());
                    if (!self->state->is_open || self->state->session_generation != generation) return;

                    bool added = false;
                    for (const orion::WindowDto& w : reply.windows) {
                        // Private and normal tab groups never mix: only offer spaces of this window's kind
                        if (w.id == active_wid || w.is_private != is_private) continue;
                        std::string name = w.name.empty() ? std::string(_("Tab Group")) : w.name;
                        std::string lowered_name = name;
                        std::transform(lowered_name.begin(), lowered_name.end(), lowered_name.begin(),
                            [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                        std::string space_label = (lowered_name.size() >= 5 &&
                            lowered_name.compare(lowered_name.size() - 5, 5, "space") == 0)
                            ? name
                            : name + " " + _("space");

                        Candidate c;
                        c.kind = Kind::action;
                        c.action = Action::new_tab_in_space;
                        c.tag = static_cast<uint64_t>(w.id.value);
                        c.title = std::string(_("Open a new tab in ")) + space_label;
                        c.dot_color = orion::design::space_color_index(w.id.value);
                        c.keywords = std::string("space group ") + name;
                        self->state->actions.push_back(std::move(c));
                        added = true;
                    }
                    if (added) {
                        command_bar_rebuild(self, true);
                    }
                });
        });
}

static void
load_library_async(CommandBar* self, MainWindow* win, guint64 generation)
{
    orion::ProfileId profile_id = main_window_get_current_profile_id(win);
    orion::gtk::WeakRefWrapper bar_weak(G_OBJECT(self));

    struct SharedLibraryLoad {
        std::vector<Candidate> history;
        std::vector<Candidate> bookmarks;
        bool history_done = false;
        bool bookmarks_done = false;
    };
    auto shared = std::make_shared<SharedLibraryLoad>();

    auto maybe_finish = [bar_weak, generation, profile_id, shared]() {
        if (!shared->history_done || !shared->bookmarks_done) return;
        auto bar_obj = bar_weak.lock();
        if (!bar_obj) return;
        CommandBar* self = APP_COMMAND_BAR(bar_obj.get());

        self->state->library_cache.profile_id = profile_id;
        self->state->library_cache.loaded_at = std::chrono::steady_clock::now();
        self->state->library_cache.history = shared->history;
        self->state->library_cache.bookmarks = shared->bookmarks;
        self->state->library_cache.valid = true;

        if (!self->state->is_open || self->state->session_generation != generation) return;
        self->state->history = shared->history;
        self->state->bookmarks = shared->bookmarks;
        command_bar_rebuild(self, true);
    };

    orion::ProfileHistoryQuery hist_query{};
    hist_query.profile_id = profile_id;
    hist_query.limit = k_history_limit;
    global_core_api->get_history_entries(hist_query,
        [shared, maybe_finish](orion::GetHistoryEntriesReply reply) {
            if (!reply.err) {
                int64_t now = static_cast<int64_t>(std::time(nullptr));
                std::vector<HistoryVisit> visits;
                visits.reserve(reply.entries.size());
                for (const orion::HistoryEntryDto& h : reply.entries) {
                    visits.push_back(HistoryVisit{
                        h.website,
                        h.address,
                        relative_time(h.visited_at.value, now),
                    });
                }
                shared->history = prepare_history(visits);
            }
            shared->history_done = true;
            maybe_finish();
        });

    global_core_api->get_bookmark_folders_by_query(profile_id,
        [profile_id, shared, maybe_finish](orion::GetBookmarkFoldersReply folder_reply) {
            std::unordered_map<int64_t, orion::BookmarkFolderDto> folders;
            if (!folder_reply.err) {
                for (const orion::BookmarkFolderDto& f : folder_reply.folders) {
                    folders[f.id.value] = f;
                }
            }

            global_core_api->get_bookmarks_by_query(orion::GetBookmarksByQuery{.profile_id = profile_id},
                [folders = std::move(folders), shared, maybe_finish](orion::GetBookmarksReply bm_reply) {
                    if (!bm_reply.err) {
                        for (const orion::BookmarkDto& b : bm_reply.bookmarks) {
                            if (b.address.empty()) continue;
                            Candidate c;
                            c.kind = Kind::bookmark;
                            c.title = b.name.empty() ? display_url(b.address) : b.name;
                            c.url = b.address;
                            c.subtitle = format_bookmark_location(b, folders);
                            shared->bookmarks.push_back(std::move(c));
                        }
                    }
                    shared->bookmarks_done = true;
                    maybe_finish();
                });
        });
}

static void
open_url(MainWindow* win, const std::string& url, bool new_tab)
{
    if (!win) return;
    OrionWebviewTabView* tab_view = main_window_get_webview_tab_view(win);
    if (!tab_view) return;

    if (new_tab || !orion_webview_tab_view_get_selected_page(tab_view)) {
        OrionWebviewTabViewNewTabOptions opts;
        opts.autoselect = true;
        opts.ignore_when_opening_setting = true;
        orion_webview_tab_view_new_tab_with_uri(tab_view, url.c_str(), opts);
    } else {
        orion::Uri uri = orion::Uri::parse_user_input(url.c_str());
        orion_webview_tab_view_load_uri(tab_view, uri);
    }
    focus_active_page(win);
}

static void
run_web_search(MainWindow* win, const std::string& query_text, bool new_tab)
{
    if (!win) return;
    orion::ProfileId profile_id = main_window_get_current_profile_id(win);
    orion::gtk::WeakRefWrapper win_weak(G_OBJECT(win));

    global_core_api->get_setting(profile_id, orion::settings::search::search_engine,
        [win_weak, query_text, new_tab](orion::GetSettingReply<orion::settings::SearchEngine> reply) {
            auto win_obj = win_weak.lock();
            if (!win_obj) return;
            MainWindow* win = MAIN_WINDOW(win_obj.get());

            orion::settings::SearchEngine engine = reply.err
                ? orion::settings::SearchEngine::kagi
                : reply.value;
            if (engine == orion::settings::SearchEngine::none) {
                AdwDialog* dialog = set_default_search_engine_dialog_new(ORION_WINDOW(win));
                adw_dialog_present(dialog, GTK_WIDGET(win));
                return;
            }
            orion::SearchEngineInfo info{};
            if (orion::get_search_engine_info(engine, &info)) {
                orion::get_search_engine_info(orion::settings::SearchEngine::kagi, &info);
            }
            orion::Uri uri = orion::get_search_uri(info.search_uri_template, query_text);
            open_url(win, uri.uri(), new_tab);
        });
}

// The open tab with tab_id in the current space, if it is still there
static AdwTabPage*
find_tab_page(MainWindow* win, orion::TabId tab_id)
{
    OrionWebviewTabView* tab_view = main_window_get_webview_tab_view(win);
    AdwTabView* actual = tab_view ? orion_webview_tab_view_get_actual_view(tab_view) : nullptr;
    if (!actual) return nullptr;
    int n_pages = adw_tab_view_get_n_pages(actual);
    for (int i = 0; i < n_pages; i++) {
        AdwTabPage* page = adw_tab_view_get_nth_page(actual, i);
        GtkWidget* child = adw_tab_page_get_child(page);
        if (child && ORION_IS_WEBVIEW_TAB_CONTAINER(child) &&
            orion_webview_tab_container_get_id(ORION_WEBVIEW_TAB_CONTAINER(child)) == tab_id) {
            return page;
        }
    }
    return nullptr;
}

// Runs fn once window_id is the window's current space. Switching spaces finishes on idle, when the
// window notifies tab-view; until then the current tab view is still the old space's.
static void
in_space(MainWindow* win, orion::WindowId window_id, std::function<void(MainWindow*)> fn)
{
    if (window_id == main_window_get_window_id(win)) {
        fn(win);
        return;
    }

    struct Pending {
        orion::WindowId window_id;
        std::function<void(MainWindow*)> fn;
        gulong handler = 0;
    };
    auto* pending = new Pending{window_id, std::move(fn)};
    pending->handler = g_signal_connect_data(win, "notify::tab-view",
        G_CALLBACK(+[](MainWindow* win, GParamSpec*, gpointer data) {
            auto* p = static_cast<Pending*>(data);
            std::function<void(MainWindow*)> fn = std::move(p->fn);
            bool arrived = main_window_get_window_id(win) == p->window_id;
            g_signal_handler_disconnect(win, p->handler); // frees p
            // Another switch got in first: drop the action rather than run it in the wrong space
            if (arrived) fn(win);
        }),
        pending, [](gpointer data, GClosure*) { delete static_cast<Pending*>(data); }, G_CONNECT_DEFAULT);
    main_window_switch_to_window_id_in_place(win, window_id);
}

static void
command_bar_invoke_entry(CommandBar* self, const RowEntry& entry, bool alternate)
{
    MainWindow* win = orion::gtk::get_root_main_window(GTK_WIDGET(self));
    const Candidate c = entry.candidate;
    bool open_new_tab = opens_in_new_tab_for(self->state, c, alternate);

    // Copy target info before closing
    std::optional<TabTarget> tab_target;
    if (c.kind == Kind::tab) {
        if (auto it = self->state->tab_targets.find(c.tag); it != self->state->tab_targets.end()) {
            tab_target = it->second;
        }
    }

    command_bar_close(self);
    if (!win) return;

    if (c.kind == Kind::tab && tab_target) {
        orion::TabId tab_id = tab_target->tab_id;
        in_space(win, tab_target->window_id, [tab_id](MainWindow* win) {
            OrionWebviewTabView* tab_view = main_window_get_webview_tab_view(win);
            if (AdwTabPage* page = tab_view ? find_tab_page(win, tab_id) : nullptr) {
                orion_webview_tab_view_set_selected_page(tab_view, page);
            }
            focus_active_page(win);
        });
        return;
    }

    if (c.action == Action::search_web) {
        run_web_search(win, c.url, open_new_tab);
        return;
    }

    if (c.kind == Kind::history || c.kind == Kind::bookmark || c.action == Action::open_address) {
        open_url(win, c.url, open_new_tab);
        return;
    }

    switch (c.action) {
        case Action::new_tab:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.new-tab", nullptr);
            break;
        case Action::new_tab_in_space:
            // Only spaces of this window's kind (private or not) are offered, see append_space_actions_async
            in_space(win, orion::WindowId(static_cast<int64_t>(c.tag)), [](MainWindow* win) {
                if (OrionWebviewTabView* tab_view = main_window_get_webview_tab_view(win)) {
                    orion_webview_tab_view_new_tab_when_loaded(tab_view);
                }
            });
            break;
        case Action::new_window:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.new-window", nullptr);
            break;
        case Action::reopen_closed_tab:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.reopen-last-closed-tab", nullptr);
            break;
        case Action::settings:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.settings", nullptr);
            break;
        case Action::downloads:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.show-downloads", nullptr);
            break;
        case Action::history:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.show-history", nullptr);
            break;
        case Action::toggle_sidebar:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.toggle-sidebar", nullptr);
            break;
        case Action::tab_overview:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.show-tab-overview", nullptr);
            break;
        case Action::add_bookmark:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.add-bookmark", nullptr);
            break;
        case Action::find_in_page:
            gtk_widget_activate_action(GTK_WIDGET(win), "win.find", nullptr);
            break;
        default:
            break;
    }
}

static void
command_bar_dismiss(CommandBar* self)
{
    orion::gtk::GObjectPtr restore = self->state->restore_focus_widget.lock();
    MainWindow* win = orion::gtk::get_root_main_window(GTK_WIDGET(self));
    command_bar_close(self);

    if (restore && GTK_IS_WIDGET(restore.get()) && gtk_widget_get_mapped(GTK_WIDGET(restore.get()))) {
        gtk_widget_grab_focus(GTK_WIDGET(restore.get()));
    } else if (win) {
        focus_active_page(win);
    }
}

// ── Signal callbacks ────────────────────────────────────────────────────

static gboolean
on_debounce_timeout(gpointer user_data)
{
    CommandBar* self = APP_COMMAND_BAR(user_data);
    self->state->debounce_source = 0;
    std::string text = gtk_editable_get_text(GTK_EDITABLE(self->search_entry));
    if (text != self->state->query) {
        self->state->query = std::move(text);
        command_bar_rebuild(self, false);
    }
    return G_SOURCE_REMOVE;
}

static void
on_search_entry_changed(CommandBar* self, GtkEditable* editable)
{
    if (self->state->setting_text || !self->state->is_open) return;
    stop_debounce(self);
    self->state->debounce_source = g_timeout_add(k_debounce_ms, on_debounce_timeout, self);
}

static void
on_search_entry_activate(CommandBar* self, GtkEntry* entry)
{
    flush_query(self);
    if (self->state->selected_index >= 0 &&
        self->state->selected_index < static_cast<int>(self->state->rows.size())) {
        GdkModifierType mods = GDK_NO_MODIFIER_MASK;
        if (GdkDisplay* display = gtk_widget_get_display(GTK_WIDGET(self))) {
            if (GdkSeat* seat = gdk_display_get_default_seat(display)) {
                if (GdkDevice* kbd = gdk_seat_get_keyboard(seat)) {
                    mods = gdk_device_get_modifier_state(kbd);
                }
            }
        }
        bool ctrl = (mods & GDK_CONTROL_MASK) != 0;
        command_bar_invoke_entry(self, self->state->rows[self->state->selected_index], ctrl);
    }
}

static void
on_result_row_activated(CommandBar* self, GtkListBoxRow* row, GtkListBox* list)
{
    flush_query(self);
    for (const RowEntry& entry : self->state->rows) {
        if (entry.row == row) {
            GdkModifierType mods = GDK_NO_MODIFIER_MASK;
            if (GdkDisplay* display = gtk_widget_get_display(GTK_WIDGET(self))) {
                if (GdkSeat* seat = gdk_display_get_default_seat(display)) {
                    if (GdkDevice* kbd = gdk_seat_get_keyboard(seat)) {
                        mods = gdk_device_get_modifier_state(kbd);
                    }
                }
            }
            bool ctrl = (mods & GDK_CONTROL_MASK) != 0;
            command_bar_invoke_entry(self, entry, ctrl);
            return;
        }
    }
}

// Clicks outside the card dismiss the bar. Clicks on the card are left alone (not claimed), so its
// result rows still get them.
static void
on_scrim_clicked(CommandBar* self, gint n_press, gdouble x, gdouble y, GtkGestureClick* gesture)
{
    if (!self->state->is_open) return;
    graphene_point_t on_card;
    graphene_point_t on_scrim = GRAPHENE_POINT_INIT(static_cast<float>(x), static_cast<float>(y));
    if (gtk_widget_compute_point(GTK_WIDGET(self->scrim), GTK_WIDGET(self->card), &on_scrim, &on_card) &&
        gtk_widget_contains(GTK_WIDGET(self->card), on_card.x, on_card.y)) {
        return;
    }
    command_bar_dismiss(self);
}

static void
on_esc_clicked(CommandBar* self, GtkButton* button)
{
    command_bar_dismiss(self);
}

static gboolean
on_command_bar_key_pressed(GtkEventControllerKey* controller, guint keyval, guint keycode,
    GdkModifierType state, gpointer user_data)
{
    CommandBar* self = APP_COMMAND_BAR(user_data);
    if (!self->state->is_open) return FALSE;

    bool ctrl = (state & GDK_CONTROL_MASK) != 0;
    bool alt = (state & GDK_ALT_MASK) != 0;
    bool shift = (state & GDK_SHIFT_MASK) != 0;

    switch (keyval) {
        case GDK_KEY_Down:
            flush_query(self);
            move_selection(self, 1, true);
            return TRUE;
        case GDK_KEY_Up:
            flush_query(self);
            move_selection(self, -1, true);
            return TRUE;
        case GDK_KEY_Page_Down:
            flush_query(self);
            move_selection(self, 5, false);
            return TRUE;
        case GDK_KEY_Page_Up:
            flush_query(self);
            move_selection(self, -5, false);
            return TRUE;
        case GDK_KEY_Return:
        case GDK_KEY_KP_Enter:
            flush_query(self);
            if (self->state->selected_index >= 0 &&
                self->state->selected_index < static_cast<int>(self->state->rows.size())) {
                command_bar_invoke_entry(self, self->state->rows[self->state->selected_index], ctrl);
            }
            return TRUE;
        case GDK_KEY_Tab:
        case GDK_KEY_ISO_Left_Tab:
            if (!ctrl && !alt) {
                flush_query(self);
                bool forward = (keyval == GDK_KEY_Tab) && !shift;
                cycle_scope(self, forward);
            }
            // Swallow Tab / Ctrl+Tab / Alt+Tab while the bar is open
            return TRUE;
        case GDK_KEY_Escape:
            if (self->state->scope) {
                set_scope(self, std::nullopt);
            } else {
                command_bar_dismiss(self);
            }
            return TRUE;
        case GDK_KEY_BackSpace:
            if (self->state->scope && gtk_entry_get_text_length(self->search_entry) == 0) {
                set_scope(self, std::nullopt);
                return TRUE;
            }
            return FALSE;
        default:
            return FALSE;
    }
}

// ── Public API ──────────────────────────────────────────────────────────

void
command_bar_update_layout(CommandBar* self, int window_height)
{
    g_return_if_fail(APP_IS_COMMAND_BAR(self));
    int top = std::clamp(static_cast<int>(window_height * 0.14), k_min_card_top, k_max_card_top);
    gtk_widget_set_margin_top(GTK_WIDGET(self->card_clamp), top);

    int max_list_h = std::max(120, window_height - top - 54 - 1 - 34 - 32);
    gtk_scrolled_window_set_max_content_height(self->results_scroll, max_list_h);
}

void
command_bar_open(CommandBar* self, const std::string& initial_text, bool replace_current_tab)
{
    g_return_if_fail(APP_IS_COMMAND_BAR(self));
    MainWindow* win = orion::gtk::get_root_main_window(GTK_WIDGET(self));
    if (!win) return;

    if (self->state->is_open) {
        bool next_mode = !replace_current_tab;
        if (self->state->new_tab_mode != next_mode) {
            self->state->new_tab_mode = next_mode;
            command_bar_update_chrome(self);
            if (trim_copy(self->state->query).empty()) {
                command_bar_rebuild(self, false);
            }
        }
        gtk_widget_grab_focus(GTK_WIDGET(self->search_entry));
        gtk_editable_select_region(GTK_EDITABLE(self->search_entry), 0, -1);
        return;
    }

    main_window_popdown_all_popovers(win);

    // Capture focus before opening
    GtkWidget* current_focus = gtk_window_get_focus(GTK_WINDOW(win));
    self->state->restore_focus_widget.reset(current_focus);

    self->state->is_open = true;
    self->state->new_tab_mode = !replace_current_tab;
    self->state->scope.reset();
    self->state->session_generation++;
    guint64 generation = self->state->session_generation;

    command_bar_update_layout(self, gtk_widget_get_height(GTK_WIDGET(win)));

    build_tabs_for_window(self, win);
    self->state->actions = build_base_actions(win);

    orion::ProfileId profile_id = main_window_get_current_profile_id(win);
    bool fresh = false;
    if (self->state->library_cache.valid && self->state->library_cache.profile_id == profile_id) {
        self->state->history = self->state->library_cache.history;
        self->state->bookmarks = self->state->library_cache.bookmarks;
        fresh = (std::chrono::steady_clock::now() - self->state->library_cache.loaded_at) < k_library_max_age;
    } else {
        self->state->history.clear();
        self->state->bookmarks.clear();
    }

    self->state->setting_text = true;
    self->state->query = initial_text;
    gtk_editable_set_text(GTK_EDITABLE(self->search_entry), initial_text.c_str());
    self->state->setting_text = false;

    command_bar_update_chrome(self);
    command_bar_rebuild(self, false);

    gtk_widget_set_visible(GTK_WIDGET(self), TRUE);
    gtk_widget_grab_focus(GTK_WIDGET(self->search_entry));
    if (!initial_text.empty()) {
        gtk_editable_select_region(GTK_EDITABLE(self->search_entry), 0, -1);
    }

    append_space_actions_async(self, win, generation);
    if (!fresh) {
        load_library_async(self, win, generation);
    }
}

void
command_bar_close(CommandBar* self)
{
    g_return_if_fail(APP_IS_COMMAND_BAR(self));
    if (!self->state->is_open) return;

    stop_debounce(self);
    self->state->is_open = false;
    self->state->session_generation++;
    self->state->restore_focus_widget.reset(nullptr);
    self->state->tab_targets.clear();
    self->state->tab_icons.clear();

    gtk_widget_set_visible(GTK_WIDGET(self), FALSE);
}

gboolean
command_bar_is_open(CommandBar* self)
{
    g_return_val_if_fail(APP_IS_COMMAND_BAR(self), FALSE);
    return self->state->is_open ? TRUE : FALSE;
}

void
command_bar_invalidate_library(CommandBar* self)
{
    g_return_if_fail(APP_IS_COMMAND_BAR(self));
    self->state->library_cache.valid = false;
}

// ── GObject lifecycle ───────────────────────────────────────────────────

static void
command_bar_dispose(GObject* object)
{
    CommandBar* self = APP_COMMAND_BAR(object);
    if (self->state) {
        stop_debounce(self);
    }
    gtk_widget_dispose_template(GTK_WIDGET(self), APP_COMMAND_BAR_TYPE);
    G_OBJECT_CLASS(command_bar_parent_class)->dispose(object);
}

static void
command_bar_finalize(GObject* object)
{
    CommandBar* self = APP_COMMAND_BAR(object);
    delete self->state;
    self->state = nullptr;
    G_OBJECT_CLASS(command_bar_parent_class)->finalize(object);
}

static void
command_bar_init(CommandBar* self)
{
    self->state = new CommandBarState();
    gtk_widget_init_template(GTK_WIDGET(self));

    GtkEventController* key_ctrl = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(key_ctrl, GTK_PHASE_CAPTURE);
    g_signal_connect(key_ctrl, "key-pressed", G_CALLBACK(on_command_bar_key_pressed), self);
    gtk_widget_add_controller(GTK_WIDGET(self), key_ctrl);
}

static void
command_bar_class_init(CommandBarClass* klass)
{
    GObjectClass* object_class = G_OBJECT_CLASS(klass);
    object_class->dispose = command_bar_dispose;
    object_class->finalize = command_bar_finalize;

    GtkWidgetClass* widget_class = GTK_WIDGET_CLASS(klass);
    gtk_widget_class_set_template_from_resource(
        widget_class, GRESOURCE_PREFIX "/src/window/main_window/command_bar.ui");

    gtk_widget_class_bind_template_child(widget_class, CommandBar, scrim);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, card_clamp);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, card);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, scope_chip);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, search_entry);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, esc_chip);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, results_divider);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, results_scroll);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, results_list);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, enter_hint_label);
    gtk_widget_class_bind_template_child(widget_class, CommandBar, alternate_hint_label);

    gtk_widget_class_bind_template_callback(widget_class, on_scrim_clicked);
    gtk_widget_class_bind_template_callback(widget_class, on_search_entry_changed);
    gtk_widget_class_bind_template_callback(widget_class, on_search_entry_activate);
    gtk_widget_class_bind_template_callback(widget_class, on_esc_clicked);
    gtk_widget_class_bind_template_callback(widget_class, on_result_row_activated);
}
