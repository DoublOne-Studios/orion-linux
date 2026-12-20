#include "favicon_util.h"
#include "custom_uri_util.h"
#include "coro_util.h"
#include "design_util.h"
#include "ref_util.h"

#include "window/main_window/main_window.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <libsoup/soup.h>

#include <common/src/defer.h>
#include <common/src/ip_address.h>
#include <core/core_api.h>

namespace orion::gtk {

namespace {

std::unordered_map<std::string, GObjectPtr>&
favicon_memory_cache()
{
    static std::unordered_map<std::string, GObjectPtr> cache;
    return cache;
}

std::unordered_map<std::string, std::vector<std::function<void(GIcon*)>>>&
inflight_favicon_callbacks()
{
    static std::unordered_map<std::string, std::vector<std::function<void(GIcon*)>>> inflight;
    return inflight;
}

//------------------------------------------------------------------------------
// Route recording. libsoup asks the session's GProxyResolver for the route of every new connection,
// so this resolver wraps the system one, passes each answer through unchanged and remembers, per
// host, whether the answer was a direct connection. The network policy reads that record, so it
// judges the route the connection really used (application and SOCKS proxies alike), with no second
// lookup to race against and nothing that blocks the main loop.
//------------------------------------------------------------------------------

// True when a resolver answer says "connect directly" and nothing else
bool
proxy_answer_is_direct(const char* const* proxies)
{
    return proxies && proxies[0] && g_strcmp0(proxies[0], "direct://") == 0 && !proxies[1];
}

// Host (lower case) -> every answer since the host's last decision was direct. A missing entry means
// no answer was seen, which counts as not direct.
std::unordered_map<std::string, bool>&
recorded_routes()
{
    static std::unordered_map<std::string, bool> routes;
    return routes;
}

constexpr size_t k_max_recorded_routes = 256;

void
record_route(const char* uri_string, const char* const* proxies)
{
    GUri* uri = uri_string ? g_uri_parse(uri_string, G_URI_FLAGS_NONE, nullptr) : nullptr;
    if (!uri) return;
    defer([uri]{ g_uri_unref(uri); });
    const char* host = g_uri_get_host(uri);
    if (!host) return;
    char* lower = g_ascii_strdown(host, -1);
    defer([lower]{ g_free(lower); });
    auto& routes = recorded_routes();
    if (routes.size() >= k_max_recorded_routes && routes.find(lower) == routes.end()) routes.clear();
    bool direct = proxy_answer_is_direct(proxies);
    auto it = routes.find(lower);
    if (it == routes.end()) routes[lower] = direct;
    else it->second = it->second && direct; // one proxied answer is enough to refuse the exemption
}

// True when the answers recorded for the host were all direct. The record is consumed.
bool
take_route_is_direct(const std::string& host)
{
    auto& routes = recorded_routes();
    auto it = routes.find(host);
    if (it == routes.end()) return false;
    bool direct = it->second;
    routes.erase(it);
    return direct;
}

#define APP_TYPE_ROUTE_RECORDING_RESOLVER (app_route_recording_resolver_get_type())
G_DECLARE_FINAL_TYPE(AppRouteRecordingResolver, app_route_recording_resolver, APP, ROUTE_RECORDING_RESOLVER, GObject)

struct _AppRouteRecordingResolver {
    GObject parent;
    GProxyResolver* inner;
};

static void app_route_recording_resolver_iface_init(GProxyResolverInterface* iface);

G_DEFINE_TYPE_WITH_CODE(AppRouteRecordingResolver, app_route_recording_resolver, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(G_TYPE_PROXY_RESOLVER, app_route_recording_resolver_iface_init))

static void
app_route_recording_resolver_dispose(GObject* object)
{
    auto* self = reinterpret_cast<AppRouteRecordingResolver*>(object);
    g_clear_object(&self->inner);
    G_OBJECT_CLASS(app_route_recording_resolver_parent_class)->dispose(object);
}

static void
app_route_recording_resolver_class_init(AppRouteRecordingResolverClass* klass)
{
    G_OBJECT_CLASS(klass)->dispose = app_route_recording_resolver_dispose;
}

static void
app_route_recording_resolver_init(AppRouteRecordingResolver* self)
{
    self->inner = G_PROXY_RESOLVER(g_object_ref(g_proxy_resolver_get_default()));
}

static gboolean
app_route_recording_resolver_is_supported(GProxyResolver* resolver)
{
    return g_proxy_resolver_is_supported(reinterpret_cast<AppRouteRecordingResolver*>(resolver)->inner);
}

static gchar**
app_route_recording_resolver_lookup(GProxyResolver* resolver, const gchar* uri, GCancellable* cancellable, GError** error)
{
    gchar** proxies = g_proxy_resolver_lookup(reinterpret_cast<AppRouteRecordingResolver*>(resolver)->inner, uri, cancellable, error);
    if (proxies) record_route(uri, proxies);
    return proxies;
}

static void
app_route_recording_resolver_lookup_async(GProxyResolver* resolver, const gchar* uri, GCancellable* cancellable,
    GAsyncReadyCallback callback, gpointer user_data)
{
    GTask* task = g_task_new(resolver, cancellable, callback, user_data);
    g_task_set_task_data(task, g_strdup(uri), g_free);
    g_proxy_resolver_lookup_async(reinterpret_cast<AppRouteRecordingResolver*>(resolver)->inner, uri, cancellable,
        [](GObject* source, GAsyncResult* res, gpointer data) {
            GTask* task = G_TASK(data);
            GError* error = nullptr;
            gchar** proxies = g_proxy_resolver_lookup_finish(G_PROXY_RESOLVER(source), res, &error);
            if (!proxies) {
                g_task_return_error(task, error);
            } else {
                record_route(static_cast<const char*>(g_task_get_task_data(task)), proxies);
                g_task_return_pointer(task, proxies, reinterpret_cast<GDestroyNotify>(g_strfreev));
            }
            g_object_unref(task);
        }, task);
}

static gchar**
app_route_recording_resolver_lookup_finish(GProxyResolver* resolver, GAsyncResult* result, GError** error)
{
    return static_cast<gchar**>(g_task_propagate_pointer(G_TASK(result), error));
}

static void
app_route_recording_resolver_iface_init(GProxyResolverInterface* iface)
{
    iface->is_supported = app_route_recording_resolver_is_supported;
    iface->lookup = app_route_recording_resolver_lookup;
    iface->lookup_async = app_route_recording_resolver_lookup_async;
    iface->lookup_finish = app_route_recording_resolver_lookup_finish;
}

SoupSession*
shared_favicon_soup_session()
{
    static SoupSession* session = nullptr;
    if (!session) {
        session = soup_session_new();
        GProxyResolver* recorder = G_PROXY_RESOLVER(g_object_new(APP_TYPE_ROUTE_RECORDING_RESOLVER, nullptr));
        soup_session_set_proxy_resolver(session, recorder); // the session keeps its own reference
        g_object_unref(recorder);
        soup_session_set_timeout(session, 6);
        soup_session_set_user_agent(session, "Mozilla/5.0 (X11; Linux) Orion/0.6");
    }
    return session;
}

// Larger images are refused before decoding: a small compressed file can declare a huge canvas
constexpr int k_max_icon_side = 1024;

// Reads the image size from its header only. False when the image is too large; true when it is
// small enough or no loader knows the format (GTK's own decoders then get their chance).
bool
favicon_dimensions_ok(const uint8_t* data, size_t size)
{
    struct Dimensions { int width = -1; int height = -1; } dims;
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
    defer([loader]{
        gdk_pixbuf_loader_close(loader, nullptr);
        g_object_unref(loader);
    });
    g_signal_connect(loader, "size-prepared", G_CALLBACK(+[](GdkPixbufLoader* l, int w, int h, gpointer user_data) {
        auto* d = static_cast<Dimensions*>(user_data);
        d->width = w;
        d->height = h;
        gdk_pixbuf_loader_set_size(l, 0, 0); // stop: no pixel buffer gets allocated
    }), &dims);

    constexpr size_t chunk = 4096;
    for (size_t offset = 0; offset < size && dims.width < 0; offset += chunk) {
        if (!gdk_pixbuf_loader_write(loader, data + offset, std::min(chunk, size - offset), nullptr)) break;
    }
    return dims.width < 0 || (dims.width <= k_max_icon_side && dims.height <= k_max_icon_side);
}

GdkTexture*
decode_favicon_bytes(const uint8_t* data, size_t size)
{
    if (!data || size == 0) return nullptr;
    if (!favicon_dimensions_ok(data, size)) return nullptr;

    GBytes* bytes = g_bytes_new(data, size);
    defer([bytes]{ g_bytes_unref(bytes); });

    // Fast path: PNG, JPEG, WebP, TIFF
    if (GdkTexture* tex = gdk_texture_new_from_bytes(bytes, nullptr)) {
        return tex;
    }

    // Fallback for .ico, .svg, .gif via GdkPixbuf -> GdkMemoryTexture (no deprecated GDK APIs)
    GInputStream* stream = g_memory_input_stream_new_from_bytes(bytes);
    defer([stream]{ g_object_unref(stream); });

    GdkPixbuf* pixbuf = gdk_pixbuf_new_from_stream_at_scale(stream, 64, 64, TRUE, nullptr, nullptr);
    if (!pixbuf) return nullptr;
    defer([pixbuf]{ g_object_unref(pixbuf); });

    int width = gdk_pixbuf_get_width(pixbuf);
    int height = gdk_pixbuf_get_height(pixbuf);
    int rowstride = gdk_pixbuf_get_rowstride(pixbuf);
    bool has_alpha = gdk_pixbuf_get_has_alpha(pixbuf);
    gsize byte_len = gdk_pixbuf_get_byte_length(pixbuf);
    const guint8* pixels = gdk_pixbuf_read_pixels(pixbuf);
    if (width <= 0 || height <= 0 || !pixels || byte_len == 0) return nullptr;

    GBytes* pixel_bytes = g_bytes_new(pixels, byte_len);
    defer([pixel_bytes]{ g_bytes_unref(pixel_bytes); });

    GdkMemoryFormat fmt = has_alpha ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8;
    return gdk_memory_texture_new(width, height, fmt, pixel_bytes, static_cast<gsize>(rowstride));
}

std::string
ascii_lower(std::string s)
{
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::string
extract_attr(const std::string& tag, const std::string& lower_tag, const char* attr_name)
{
    size_t pos = 0;
    size_t name_len = std::strlen(attr_name);
    while ((pos = lower_tag.find(attr_name, pos)) != std::string::npos) {
        bool left_ok = (pos == 0) || std::isspace(static_cast<unsigned char>(lower_tag[pos - 1])) ||
            lower_tag[pos - 1] == '"' || lower_tag[pos - 1] == '\'';
        size_t i = pos + name_len;
        while (i < lower_tag.size() && std::isspace(static_cast<unsigned char>(lower_tag[i]))) i++;
        if (left_ok && i < lower_tag.size() && lower_tag[i] == '=') {
            i++;
            while (i < lower_tag.size() && std::isspace(static_cast<unsigned char>(lower_tag[i]))) i++;
            if (i >= tag.size()) return "";
            char quote = tag[i];
            if (quote == '"' || quote == '\'') {
                size_t end = tag.find(quote, i + 1);
                if (end != std::string::npos) {
                    return tag.substr(i + 1, end - (i + 1));
                }
                return "";
            }
            size_t end = i;
            while (end < tag.size() && !std::isspace(static_cast<unsigned char>(tag[end])) && tag[end] != '>') {
                end++;
            }
            return tag.substr(i, end - i);
        }
        pos += name_len;
    }
    return "";
}

std::string
resolve_relative_url(GUri* base_uri, const std::string& fallback_base, const std::string& href)
{
    if (href.empty()) return "";
    if (g_ascii_strncasecmp(href.c_str(), "http://", 7) == 0 ||
        g_ascii_strncasecmp(href.c_str(), "https://", 8) == 0 ||
        g_ascii_strncasecmp(href.c_str(), "data:", 5) == 0) {
        return href;
    }
    GUri* owned_base = nullptr;
    if (!base_uri) {
        owned_base = g_uri_parse(fallback_base.c_str(), G_URI_FLAGS_NONE, nullptr);
        base_uri = owned_base;
    }
    defer([owned_base]{ if (owned_base) g_uri_unref(owned_base); });
    if (!base_uri) return "";

    GUri* resolved = g_uri_parse_relative(base_uri, href.c_str(), G_URI_FLAGS_NONE, nullptr);
    if (!resolved) return "";
    defer([resolved]{ g_uri_unref(resolved); });

    char* str = g_uri_to_string(resolved);
    std::string out = str ? str : "";
    g_free(str);
    return out;
}

// Extracts icon URLs from HTML <head>, ordered best-first
std::vector<std::string>
extract_html_icon_urls(const char* html_data, size_t html_len, GUri* base_uri, const std::string& fallback_base)
{
    size_t scan_len = std::min<size_t>(html_len, 131072);
    std::string html(html_data, scan_len);
    std::string lower = ascii_lower(html);

    size_t head_end = lower.find("</head>");
    if (head_end != std::string::npos) {
        scan_len = head_end;
    }

    struct ScoredUrl {
        int priority;
        std::string url;
    };
    std::vector<ScoredUrl> found;

    size_t pos = 0;
    while (pos < scan_len && (pos = lower.find("<link", pos)) != std::string::npos) {
        if (pos + 5 < lower.size() && !std::isspace(static_cast<unsigned char>(lower[pos + 5])) && lower[pos + 5] != '/') {
            pos += 5;
            continue;
        }
        size_t close = lower.find('>', pos + 5);
        if (close == std::string::npos || close > scan_len + 1024) break;

        std::string tag = html.substr(pos, close - pos + 1);
        std::string lower_tag = lower.substr(pos, close - pos + 1);
        pos = close + 1;

        std::string rel = ascii_lower(extract_attr(tag, lower_tag, "rel"));
        if (rel.find("icon") == std::string::npos) continue;
        // Skip Safari monochrome mask-icon unless nothing else exists
        int priority = 2;
        if (rel.find("mask-icon") != std::string::npos) {
            priority = 0;
        } else if (rel == "icon" || rel == "shortcut icon") {
            priority = 3;
        } else if (rel.find("apple-touch-icon") != std::string::npos) {
            priority = 2;
        }

        std::string href = extract_attr(tag, lower_tag, "href");
        std::string resolved = resolve_relative_url(base_uri, fallback_base, href);
        if (!resolved.empty()) {
            found.push_back({priority, std::move(resolved)});
        }
    }

    std::stable_sort(found.begin(), found.end(),
        [](const ScoredUrl& a, const ScoredUrl& b) { return a.priority > b.priority; });

    std::vector<std::string> urls;
    for (auto& item : found) {
        if (std::find(urls.begin(), urls.end(), item.url) == urls.end()) {
            urls.push_back(std::move(item.url));
        }
    }
    return urls;
}

GdkTexture*
decode_data_uri_favicon(const std::string& data_uri)
{
    size_t comma = data_uri.find(',');
    if (comma == std::string::npos) return nullptr;
    std::string header = ascii_lower(data_uri.substr(0, comma));
    std::string payload = data_uri.substr(comma + 1);
    if (header.find(";base64") != std::string::npos) {
        gsize out_len = 0;
        guchar* decoded = g_base64_decode(payload.c_str(), &out_len);
        if (!decoded) return nullptr;
        defer([decoded]{ g_free(decoded); });
        return decode_favicon_bytes(decoded, out_len);
    }
    char* unescaped = g_uri_unescape_string(payload.c_str(), nullptr);
    if (!unescaped) return nullptr;
    defer([unescaped]{ g_free(unescaped); });
    return decode_favicon_bytes(reinterpret_cast<const uint8_t*>(unescaped), std::strlen(unescaped));
}

// One cache entry per site (host); pages without a host are keyed by their URL
std::string
favicon_cache_key(const std::string& url)
{
    std::string host = orion::design::host_of(url);
    return !host.empty() ? host : url;
}

// Bumped by forget_favicon_for_url. A lookup belongs to the generation it started in, and is keyed
// "<cache key>\n<generation>": one started before a forget still answers its own callers, but it no
// longer fills the cache nor serves callers that come after the forget.
std::unordered_map<std::string, uint64_t>&
favicon_generations()
{
    static std::unordered_map<std::string, uint64_t> generations;
    return generations;
}

std::string
favicon_lookup_key(const std::string& cache_key)
{
    return cache_key + '\n' + std::to_string(favicon_generations()[cache_key]);
}

void
finish_inflight(const std::string& lookup_key, GdkTexture* texture)
{
    std::string cache_key = lookup_key.substr(0, lookup_key.rfind('\n'));
    if (texture && favicon_lookup_key(cache_key) == lookup_key) {
        favicon_memory_cache()[cache_key] = GObjectPtr(G_OBJECT(g_object_ref(texture)));
    }
    auto it = inflight_favicon_callbacks().find(lookup_key);
    if (it == inflight_favicon_callbacks().end()) return;
    auto callbacks = std::move(it->second);
    inflight_favicon_callbacks().erase(it);
    for (auto& cb : callbacks) {
        if (cb) cb(texture ? G_ICON(texture) : nullptr);
    }
}

// Only the site's favicon is stored, under its root: full page addresses stay out of the favicon table
void
persist_favicon_bytes(const std::string& site_root, const std::string& icon_url, const uint8_t* data, size_t len)
{
    if (!global_core_api || site_root.empty() || !data || len == 0) return;
    orion::SetFaviconQuery query;
    query.page_url = site_root;
    query.icon_url = icon_url;
    query.data = std::vector<uint8_t>(data, data + len);
    global_core_api->set_favicon(std::move(query), [](orion::Error){});
}

//------------------------------------------------------------------------------
// Size- and time-limited GET: the body is read in chunks and the read stops at max_bytes or at the
// deadline, so a huge, endless or trickling response never holds the lookup. (Each send or read also
// times out after the session's 6 s of silence.)
//------------------------------------------------------------------------------

//------------------------------------------------------------------------------
// Network policy: a lookup may not reach loopback, link-local or private addresses, unless the
// site itself is on one. Checked on the URL before any connection (literal addresses), on every
// redirect hop, and on the address each connection actually reached (names resolved at connect
// time, so a name that changes its answer between check and connect is still caught).
//------------------------------------------------------------------------------

struct NetworkPolicy {
    std::string site_host;        // host of the site root, lower case
    bool site_decided = false;    // set once the first connection to the site has been seen
    bool site_is_private = false; // the site itself is on a non-public address
};

// The check is on the address, not on the name: the bytes come from the socket or the URL literal.
bool
inet_address_is_non_public(GInetAddress* addr)
{
    if (!addr) return true;
    return orion::ip::is_non_public_address(g_inet_address_to_bytes(addr), g_inet_address_get_native_size(addr));
}

// True when the URI's host is an IP literal on a non-public address
bool
uri_has_non_public_literal_host(GUri* uri)
{
    const char* host = uri ? g_uri_get_host(uri) : nullptr;
    if (!host || !g_hostname_is_ip_address(host)) return false;
    GInetAddress* addr = g_inet_address_new_from_string(host);
    defer([addr]{ if (addr) g_object_unref(addr); });
    return inet_address_is_non_public(addr);
}

std::string
lower_host_of(const std::string& url)
{
    GUri* uri = g_uri_parse(url.c_str(), G_URI_FLAGS_NONE, nullptr);
    if (!uri) return {};
    defer([uri]{ g_uri_unref(uri); });
    const char* host = g_uri_get_host(uri);
    char* lower = host ? g_ascii_strdown(host, -1) : nullptr;
    std::string out = lower ? lower : "";
    g_free(lower);
    return out;
}

// Whether a request to this URI is allowed before connecting. A non-public literal address is allowed
// only for the site itself, until the site is decided, or when the site turned out to be private.
bool
policy_allows_uri(NetworkPolicy& policy, GUri* uri)
{
    if (!uri) return false;
    if (!uri_has_non_public_literal_host(uri)) return true;
    if (policy.site_decided) return policy.site_is_private;
    // The first request to a site on a literal address is allowed so that the connection can be made.
    // Whether the site is private is decided after it connects, and only if it connected directly.
    const char* host = g_uri_get_host(uri);
    char* lower = g_ascii_strdown(host, -1);
    defer([lower]{ g_free(lower); });
    return policy.site_host == lower;
}

// status (0 when no response), body (up to max_bytes, may be null), final URI after redirects, and
// whether the body was cut at max_bytes
using BoundedFetchCb = std::function<void(guint status, GBytes* body, GUri* final_uri, bool truncated)>;

struct BoundedFetch {
    SoupMessage* msg = nullptr;
    GInputStream* stream = nullptr;
    GByteArray* data = g_byte_array_new();
    gsize max_bytes = 0;
    gint64 deadline = 0; // monotonic time
    BoundedFetchCb cb;
    std::shared_ptr<NetworkPolicy> policy;
    GCancellable* cancellable = g_cancellable_new();
    bool blocked = false; // refused by the network policy

    ~BoundedFetch()
    {
        if (stream) {
            // Closing before the end drops the connection instead of downloading the rest
            g_input_stream_close_async(stream, G_PRIORITY_DEFAULT_IDLE, nullptr, nullptr, nullptr);
            g_object_unref(stream);
        }
        if (msg) {
            g_signal_handlers_disconnect_by_data(msg, this);
            g_object_unref(msg);
        }
        if (cancellable) g_object_unref(cancellable);
        if (data) g_byte_array_unref(data);
    }
};

void
bounded_fetch_finish(std::unique_ptr<BoundedFetch> f, bool truncated)
{
    guint status = (f->msg && !f->blocked) ? soup_message_get_status(f->msg) : 0;
    GBytes* body = f->blocked ? nullptr : g_byte_array_free_to_bytes(f->data);
    if (f->blocked) { g_byte_array_unref(f->data); }
    f->data = nullptr;
    defer([body]{ if (body) g_bytes_unref(body); });
    f->cb(status, body, (f->msg && !f->blocked) ? soup_message_get_uri(f->msg) : nullptr, truncated);
}

void
bounded_fetch_read(std::unique_ptr<BoundedFetch> f)
{
    // Ask for one byte past the limit, to tell "exactly max_bytes" from "too long"
    gsize chunk = std::min<gsize>(f->max_bytes + 1 - f->data->len, 16 * 1024);
    BoundedFetch* raw = f.release();
    g_input_stream_read_bytes_async(raw->stream, chunk, G_PRIORITY_DEFAULT_IDLE, nullptr,
        [](GObject* source, GAsyncResult* res, gpointer user_data) {
            std::unique_ptr<BoundedFetch> f(static_cast<BoundedFetch*>(user_data));
            GBytes* bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), res, nullptr);
            gsize n = 0;
            if (bytes) {
                const auto* chunk_data = static_cast<const guint8*>(g_bytes_get_data(bytes, &n));
                if (n > 0) g_byte_array_append(f->data, chunk_data, static_cast<guint>(n));
                g_bytes_unref(bytes);
            }
            if (n == 0) { // end of body, or a read error
                bounded_fetch_finish(std::move(f), false);
            } else if (f->data->len > f->max_bytes) {
                g_byte_array_set_size(f->data, static_cast<guint>(f->max_bytes));
                bounded_fetch_finish(std::move(f), true);
            } else if (g_get_monotonic_time() > f->deadline) {
                bounded_fetch_finish(std::move(f), true); // out of time: the body is incomplete
            } else {
                bounded_fetch_read(std::move(f));
            }
        }, raw);
}

void
refuse_fetch(BoundedFetch* f)
{
    f->blocked = true;
    g_cancellable_cancel(f->cancellable);
}

void
bounded_fetch(const std::string& url, gsize max_bytes, gint64 deadline,
    std::shared_ptr<NetworkPolicy> policy, BoundedFetchCb cb)
{
    SoupMessage* msg = soup_message_new("GET", url.c_str());
    if (!msg || !policy_allows_uri(*policy, soup_message_get_uri(msg))) {
        if (msg) g_object_unref(msg);
        cb(0, nullptr, nullptr, false);
        return;
    }
    // A pooled connection was checked for some other lookup, so every request makes its own
    soup_message_add_flags(msg, SOUP_MESSAGE_NEW_CONNECTION);

    auto* f = new BoundedFetch();
    f->msg = msg;
    f->max_bytes = max_bytes;
    f->deadline = deadline;
    f->cb = std::move(cb);
    f->policy = std::move(policy);

    // Each redirect hop restarts the message with its new URI
    g_signal_connect(msg, "restarted", G_CALLBACK(+[](SoupMessage* m, gpointer data) {
        auto* f = static_cast<BoundedFetch*>(data);
        if (!policy_allows_uri(*f->policy, soup_message_get_uri(m))) refuse_fetch(f);
    }), f);

    // The address the socket actually reached, judged when the connection is made and before any
    // request bytes are sent. Whether the route was direct comes from the answer the session's route
    // recording resolver gave libsoup for this host, so a proxy of any kind (application, SOCKS) is seen.
    g_signal_connect(msg, "network-event", G_CALLBACK(+[](SoupMessage* m, GSocketClientEvent event, GIOStream* conn, gpointer data) {
        auto* f = static_cast<BoundedFetch*>(data);
        if (event != G_SOCKET_CLIENT_CONNECTED) return;
        if (!G_IS_SOCKET_CONNECTION(conn)) return;
        GSocketAddress* remote = g_socket_connection_get_remote_address(G_SOCKET_CONNECTION(conn), nullptr);
        if (!remote) { refuse_fetch(f); return; }
        defer([remote]{ g_object_unref(remote); });
        bool non_public = G_IS_INET_SOCKET_ADDRESS(remote)
            && inet_address_is_non_public(g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(remote)));
        NetworkPolicy& policy = *f->policy;
        const char* host = g_uri_get_host(soup_message_get_uri(m));
        char* lower = host ? g_ascii_strdown(host, -1) : g_strdup("");
        defer([lower]{ g_free(lower); });
        if (!policy.site_decided && policy.site_host == lower) {
            // First connection of the lookup is to the site itself: the site is private only when that
            // connection went straight to a non-public address. With no recorded answer, or any proxy,
            // the address belongs to the proxy or is unknown, so there is no exemption.
            policy.site_decided = true;
            policy.site_is_private = take_route_is_direct(lower) && non_public;
        }
        if (non_public && !policy.site_is_private) refuse_fetch(f);
    }), f);

    soup_session_send_async(shared_favicon_soup_session(), msg, G_PRIORITY_DEFAULT_IDLE, f->cancellable,
        [](GObject* source, GAsyncResult* res, gpointer user_data) {
            std::unique_ptr<BoundedFetch> f(static_cast<BoundedFetch*>(user_data));
            f->stream = soup_session_send_finish(SOUP_SESSION(source), res, nullptr);
            guint status = soup_message_get_status(f->msg);
            if (f->blocked || !f->stream || status < 200 || status >= 400) {
                if (f->blocked && f->stream) { g_object_unref(f->stream); f->stream = nullptr; }
                bounded_fetch_finish(std::move(f), false);
                return;
            }
            bounded_fetch_read(std::move(f));
        }, f);
}

//------------------------------------------------------------------------------
// HTTP lookup: the site root's <link rel="icon"> candidates, then /favicon.ico and
// /apple-touch-icon.png, tried in order within one time budget.
//------------------------------------------------------------------------------

constexpr gsize k_max_html_bytes = 128 * 1024;
constexpr gsize k_max_icon_bytes = 512 * 1024;
constexpr size_t k_max_html_icon_candidates = 4; // the two conventional paths always get a turn too
constexpr gint64 k_lookup_budget_us = 15 * G_USEC_PER_SEC;

struct CandidateFetchState {
    std::string cache_key;
    std::string site_root;
    std::shared_ptr<NetworkPolicy> policy = std::make_shared<NetworkPolicy>();
    std::vector<std::string> icon_urls;
    size_t index = 0;
    gint64 deadline = 0;
};

void
fetch_next_icon_candidate(std::shared_ptr<CandidateFetchState> st)
{
    while (st->index < st->icon_urls.size()) {
        if (g_get_monotonic_time() > st->deadline) break;

        const std::string& icon_url = st->icon_urls[st->index];
        if (g_ascii_strncasecmp(icon_url.c_str(), "data:", 5) == 0) {
            if (GdkTexture* tex = decode_data_uri_favicon(icon_url)) {
                defer([tex]{ g_object_unref(tex); });
                finish_inflight(st->cache_key, tex);
                return;
            }
            st->index++;
            continue;
        }

        bounded_fetch(icon_url, k_max_icon_bytes, st->deadline, st->policy, [st](guint status, GBytes* body, GUri*, bool truncated) {
            if (body && !truncated && status >= 200 && status < 400) {
                gsize len = 0;
                const auto* raw = static_cast<const uint8_t*>(g_bytes_get_data(body, &len));
                if (GdkTexture* tex = decode_favicon_bytes(raw, len)) {
                    defer([tex]{ g_object_unref(tex); });
                    persist_favicon_bytes(st->site_root, st->icon_urls[st->index], raw, len);
                    finish_inflight(st->cache_key, tex);
                    return;
                }
            }
            st->index++;
            fetch_next_icon_candidate(st);
        });
        return;
    }

    finish_inflight(st->cache_key, nullptr);
}

void
add_icon_candidate(CandidateFetchState* st, std::string url)
{
    if (std::find(st->icon_urls.begin(), st->icon_urls.end(), url) == st->icon_urls.end()) {
        st->icon_urls.push_back(std::move(url));
    }
}

void
fetch_favicon_over_http(const std::string& cache_key, const std::string& site_root)
{
    // Only ever request the site's home page, never the page itself: history and bookmark rows can
    // hold one-time links (sign-in, password reset, unsubscribe) that a background GET would use up,
    // and full addresses would tell sites which pages are open here.
    if (site_root.empty()) {
        finish_inflight(cache_key, nullptr);
        return;
    }

    auto st = std::make_shared<CandidateFetchState>();
    st->cache_key = cache_key;
    st->site_root = site_root;
    st->policy->site_host = lower_host_of(site_root);
    st->deadline = g_get_monotonic_time() + k_lookup_budget_us;

    bounded_fetch(site_root, k_max_html_bytes, st->deadline, st->policy, [st](guint status, GBytes* body, GUri* final_uri, bool) {
        if (body && status >= 200 && status < 400) {
            gsize len = 0;
            const char* data = static_cast<const char*>(g_bytes_get_data(body, &len));
            std::vector<std::string> found = extract_html_icon_urls(data, len, final_uri, st->site_root);
            if (found.size() > k_max_html_icon_candidates) found.resize(k_max_html_icon_candidates);
            for (std::string& url : found) add_icon_candidate(st.get(), std::move(url));
        }
        add_icon_candidate(st.get(), st->site_root + "favicon.ico");
        add_icon_candidate(st.get(), st->site_root + "apple-touch-icon.png");
        fetch_next_icon_candidate(st);
    });
}

void
check_core_db_then_http(const std::string& cache_key, const std::string& page_url, const std::string& site_root)
{
    if (!global_core_api) {
        if (orion::design::is_web_url(page_url)) {
            fetch_favicon_over_http(cache_key, site_root);
        } else {
            finish_inflight(cache_key, nullptr);
        }
        return;
    }

    global_core_api->get_favicon(page_url,
        [cache_key, page_url, site_root](orion::GetFaviconReply reply) {
            if (!reply.err && reply.found && !reply.data.empty()) {
                if (GdkTexture* tex = decode_favicon_bytes(reply.data.data(), reply.data.size())) {
                    defer([tex]{ g_object_unref(tex); });
                    finish_inflight(cache_key, tex);
                    return;
                }
            }

            if (!site_root.empty() && site_root != page_url) {
                global_core_api->get_favicon(site_root,
                    [cache_key, page_url, site_root](orion::GetFaviconReply root_reply) {
                        if (!root_reply.err && root_reply.found && !root_reply.data.empty()) {
                            if (GdkTexture* tex = decode_favicon_bytes(root_reply.data.data(), root_reply.data.size())) {
                                defer([tex]{ g_object_unref(tex); });
                                finish_inflight(cache_key, tex);
                                return;
                            }
                        }
                        if (orion::design::is_web_url(page_url)) {
                            fetch_favicon_over_http(cache_key, site_root);
                        } else {
                            finish_inflight(cache_key, nullptr);
                        }
                    });
                return;
            }

            if (orion::design::is_web_url(page_url)) {
                fetch_favicon_over_http(cache_key, site_root);
            } else {
                finish_inflight(cache_key, nullptr);
            }
        });
}

} // namespace

#if defined(ENABLE_WEBKIT) && ENABLE_WEBKIT

static void
icon_callback(GObject* source, GAsyncResult* result, gpointer user_data)
{
    WebKitFaviconDatabase* db = WEBKIT_FAVICON_DATABASE(source);
    GtkImage* image = GTK_IMAGE(user_data);

    GError* err = NULL;
    GdkTexture* icon = webkit_favicon_database_get_favicon_finish(db, result, &err);
    if(!err)
    {
        gtk_image_set_from_gicon(image, G_ICON(icon));
        g_object_unref(icon);
    }
    else
    {
        log_verbose("favicon_util: %s", err->message);
        g_error_free(err);
        gtk_image_set_from_icon_name(image, "globe-alt2-symbolic");
    }

    g_object_unref(image);
}

#endif

void
load_gtk_image_favicon_from_uri(OrionWindow* win, GtkImage* image, const gchar* uri)
{
#if defined(ENABLE_WEBKIT) && ENABLE_WEBKIT
    if (g_strcmp0(uri, "orion://newtab/") == 0)
    {
        gtk_image_set_from_icon_name(image, "compass-symbolic");
    }
    else if(strlen(uri))
    {
        WebExtensionWebViewFactory& factory = orion_window_get_webview_factory(win);
        WebKitNetworkSession* session = reinterpret_cast<WebKitNetworkSession*>(factory.network_session());
        WebKitFaviconDatabase* db = webkit_website_data_manager_get_favicon_database(webkit_network_session_get_website_data_manager(session));
        g_object_ref(image);
        
        webkit_favicon_database_get_favicon(db, uri, NULL, icon_callback, image);
    }
    else
    {
        gtk_image_set_from_icon_name(image, "globe-alt2-symbolic");
    }

#else

    gtk_image_set_from_icon_name(image, "orion-logo");

#endif
}

async_task<GIcon*>
get_icon_for_uri(OrionWindow* win, const orion::Uri& uri)
{
    if(uri.known_scheme() == orion::Uri::Scheme::orion)
    {
        co_return custom_uri_get_corresponding_icon(uri.uri());
    }
    else
    {
        WebExtensionWebViewFactory& factory = orion_window_get_webview_factory(win);
#if defined(ENABLE_WEBKIT) && ENABLE_WEBKIT
        WebKitNetworkSession* session = reinterpret_cast<WebKitNetworkSession*>(factory.network_session());
        WebKitFaviconDatabase* db = webkit_website_data_manager_get_favicon_database(webkit_network_session_get_website_data_manager(session));

        GlibResult res = co_await orion::gtk::await<webkit_favicon_database_get_favicon, webkit_favicon_database_get_favicon_finish>(
            db,
            uri.uri().c_str(),
            nullptr
        );

        if(!orion::gtk::log_result_error(res))
        {
            co_return G_ICON(res.value());
        }
        else
        {
            co_return NULL;
        }
#else
        co_return NULL; // Fallback if WebKit is not enabled
#endif // defined(ENABLE_WEBKIT) && ENABLE_WEBKIT
    }
}

void
forget_favicon_for_url(const std::string& url)
{
    std::string cache_key = favicon_cache_key(url);
    favicon_memory_cache().erase(cache_key);
    favicon_generations()[cache_key]++;
}

void
load_favicon_for_url(OrionWindow* win, const std::string& url, std::function<void(GIcon*)> cb)
{
    if (url.empty()) {
        if (cb) cb(nullptr);
        return;
    }

    orion::Uri parsed = orion::Uri::parse_strict(url.c_str());
    if (parsed.known_scheme() == orion::Uri::Scheme::orion) {
        GIcon* icon = custom_uri_get_corresponding_icon(parsed.uri());
        if (cb) cb(icon);
        if (icon) g_object_unref(icon);
        return;
    }

    std::string site_root = orion::design::site_root_of(url);
    std::string cache_key = favicon_cache_key(url);

    auto mem_it = favicon_memory_cache().find(cache_key);
    if (mem_it != favicon_memory_cache().end() && mem_it->second) {
        if (cb) cb(G_ICON(mem_it->second.get()));
        return;
    }

    // Same-generation callers share one lookup
    std::string lookup_key = favicon_lookup_key(cache_key);
    auto& inflight = inflight_favicon_callbacks();
    auto inf_it = inflight.find(lookup_key);
    if (inf_it != inflight.end()) {
        inf_it->second.push_back(std::move(cb));
        return;
    }
    inflight[lookup_key].push_back(std::move(cb));

#if defined(ENABLE_WEBKIT) && ENABLE_WEBKIT
    if (win) {
        WebExtensionWebViewFactory& factory = orion_window_get_webview_factory(win);
        WebKitNetworkSession* session = reinterpret_cast<WebKitNetworkSession*>(factory.network_session());
        WebKitFaviconDatabase* db = session
            ? webkit_website_data_manager_get_favicon_database(
                webkit_network_session_get_website_data_manager(session))
            : nullptr;
        if (db) {
            struct WkCheckCtx {
                std::string lookup_key;
                std::string page_url;
                std::string site_root;
            };
            auto* ctx = new WkCheckCtx{lookup_key, url, site_root};
            webkit_favicon_database_get_favicon(db, url.c_str(), nullptr,
                [](GObject* source, GAsyncResult* res, gpointer user_data) {
                    std::unique_ptr<WkCheckCtx> ctx(static_cast<WkCheckCtx*>(user_data));
                    WebKitFaviconDatabase* db = WEBKIT_FAVICON_DATABASE(source);
                    GError* err = nullptr;
                    GdkTexture* tex = webkit_favicon_database_get_favicon_finish(db, res, &err);
                    if (err) g_error_free(err);
                    if (tex) {
                        defer([tex]{ g_object_unref(tex); });
                        finish_inflight(ctx->lookup_key, tex);
                        return;
                    }

                    if (!ctx->site_root.empty() && ctx->site_root != ctx->page_url) {
                        auto* ctx2 = new WkCheckCtx(std::move(*ctx));
                        webkit_favicon_database_get_favicon(db, ctx2->site_root.c_str(), nullptr,
                            [](GObject* source2, GAsyncResult* res2, gpointer user_data2) {
                                std::unique_ptr<WkCheckCtx> ctx2(static_cast<WkCheckCtx*>(user_data2));
                                GError* err2 = nullptr;
                                GdkTexture* tex2 = webkit_favicon_database_get_favicon_finish(
                                    WEBKIT_FAVICON_DATABASE(source2), res2, &err2);
                                if (err2) g_error_free(err2);
                                if (tex2) {
                                    defer([tex2]{ g_object_unref(tex2); });
                                    finish_inflight(ctx2->lookup_key, tex2);
                                    return;
                                }
                                check_core_db_then_http(ctx2->lookup_key, ctx2->page_url, ctx2->site_root);
                            }, ctx2);
                        return;
                    }

                    check_core_db_then_http(ctx->lookup_key, ctx->page_url, ctx->site_root);
                }, ctx);
            return;
        }
    }
#endif

    check_core_db_then_http(lookup_key, url, site_root);
}

} // namespace orion::gtk
