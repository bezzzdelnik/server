/*
 * Copyright (c) 2011 Sveriges Television AB <info@casparcg.com>
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 */

#include "../StdAfx.h"

#include "flash_npapi_host.h"

#include <common/env.h>
#include <common/utf.h>

#include <boost/filesystem.hpp>

#include <dlfcn.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#define XP_UNIX 1
#define MOZ_X11 1
#include "npapi.h"
#include "npfunctions.h"
#include "npruntime.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace caspar { namespace flash {
namespace {

std::mutex& plugin_mutex()
{
    static std::mutex m;
    return m;
}

struct identifier
{
    std::string name;
};

std::map<std::string, identifier*>& global_identifiers()
{
    static std::map<std::string, identifier*> ids;
    return ids;
}

identifier* intern_global(const std::string& name)
{
    auto& ids = global_identifiers();
    auto  it  = ids.find(name);
    if (it != ids.end())
        return it->second;
    auto* id = new identifier{name};
    ids[name] = id;
    return id;
}

struct plugin_runtime
{
    void*             lib         = nullptr;
    NP_InitializeFunc initialize  = nullptr;
    NP_ShutdownFunc   shutdown    = nullptr;
    NPPluginFuncs     plugin_funcs{};
    int               refs        = 0;
    bool              initialized = false;
};

plugin_runtime& runtime()
{
    static plugin_runtime rt;
    return rt;
}

NPNetscapeFuncs& browser_funcs()
{
    static NPNetscapeFuncs funcs{};
    return funcs;
}

std::string percent_encode_path(const std::string& path)
{
    static const char* hex = "0123456789ABCDEF";
    std::string        out;
    out.reserve(path.size() * 3);
    for (unsigned char c : path) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '/' || c == '-' ||
            c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

std::string percent_decode(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex_value(in[i + 1]);
            const int lo = hex_value(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i] == '+' ? ' ' : in[i]);
    }
    return out;
}

std::string file_url_to_path(const std::string& url)
{
    std::string value = url;
    const auto  hash  = value.find('#');
    if (hash != std::string::npos)
        value.resize(hash);
    const auto query = value.find('?');
    if (query != std::string::npos)
        value.resize(query);

    if (value.compare(0, 7, "file://") == 0) {
        value = value.substr(7);
        if (value.compare(0, 9, "localhost") == 0)
            value = value.substr(9);
    }
    return percent_decode(value);
}

std::string dirname_of(const std::string& path)
{
    const auto pos = path.find_last_of('/');
    if (pos == std::string::npos)
        return ".";
    if (pos == 0)
        return "/";
    return path.substr(0, pos);
}

std::string resolve_url(const std::string& base_url, const std::string& url)
{
    if (url.compare(0, 7, "file://") == 0 || url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0)
        return url;
    if (!url.empty() && url[0] == '/')
        return std::string("file://") + percent_encode_path(url);

    const auto base_path = file_url_to_path(base_url);
    const auto joined    = dirname_of(base_path) + "/" + url;
    return std::string("file://") + percent_encode_path(joined);
}

bool read_file_bytes(const std::string& path, std::vector<char>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size < 0)
        return false;
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (size > 0)
        in.read(out.data(), size);
    return static_cast<bool>(in) || size == 0;
}

std::wstring xml_escape(const std::wstring& in)
{
    std::wstring out;
    out.reserve(in.size());
    for (wchar_t c : in) {
        switch (c) {
            case L'&':
                out += L"&amp;";
                break;
            case L'<':
                out += L"&lt;";
                break;
            case L'>':
                out += L"&gt;";
                break;
            case L'"':
                out += L"&quot;";
                break;
            default:
                out.push_back(c);
                break;
        }
    }
    return out;
}

struct invoke_arg
{
    enum class kind
    {
        number,
        string,
        boolean,
        null_value
    } type = kind::null_value;
    double       number  = 0.0;
    bool         boolean = false;
    std::wstring string;
};

struct invoke_request
{
    std::wstring            name;
    std::vector<invoke_arg> args;
};

std::wstring extract_tag_value(const std::wstring& xml, const std::wstring& tag, size_t& pos)
{
    const auto open = L"<" + tag + L">";
    const auto close = L"</" + tag + L">";
    const auto start = xml.find(open, pos);
    if (start == std::wstring::npos)
        return {};
    const auto value_start = start + open.size();
    const auto end         = xml.find(close, value_start);
    if (end == std::wstring::npos)
        return {};
    pos = end + close.size();
    auto value = xml.substr(value_start, end - value_start);
    if (value.size() >= 9 && value.compare(0, 9, L"<![CDATA[") == 0) {
        const auto cdata_end = value.rfind(L"]]>");
        if (cdata_end != std::wstring::npos)
            value = value.substr(9, cdata_end - 9);
    }
    return value;
}

invoke_request parse_invoke(const std::wstring& xml)
{
    invoke_request req;
    const auto     name_pos = xml.find(L"name=\"");
    if (name_pos != std::wstring::npos) {
        const auto start = name_pos + 6;
        const auto end   = xml.find(L'"', start);
        if (end != std::wstring::npos)
            req.name = xml.substr(start, end - start);
    }

    size_t pos = 0;
    while (pos < xml.size()) {
        const auto next_number = xml.find(L"<number>", pos);
        const auto next_string = xml.find(L"<string>", pos);
        const auto next_true   = xml.find(L"<true/>", pos);
        const auto next_false  = xml.find(L"<false/>", pos);
        const auto next_null   = xml.find(L"<null/>", pos);
        size_t     next        = std::wstring::npos;
        auto       consider    = [&](size_t candidate) {
            if (candidate != std::wstring::npos && (next == std::wstring::npos || candidate < next))
                next = candidate;
        };
        consider(next_number);
        consider(next_string);
        consider(next_true);
        consider(next_false);
        consider(next_null);
        if (next == std::wstring::npos)
            break;

        invoke_arg arg;
        if (next == next_number) {
            size_t p     = next;
            arg.type     = invoke_arg::kind::number;
            arg.number   = std::wcstod(extract_tag_value(xml, L"number", p).c_str(), nullptr);
            pos          = p;
        } else if (next == next_string) {
            size_t p   = next;
            arg.type   = invoke_arg::kind::string;
            arg.string = extract_tag_value(xml, L"string", p);
            pos        = p;
        } else if (next == next_true) {
            arg.type    = invoke_arg::kind::boolean;
            arg.boolean = true;
            pos         = next + 7;
        } else if (next == next_false) {
            arg.type    = invoke_arg::kind::boolean;
            arg.boolean = false;
            pos         = next + 8;
        } else {
            arg.type = invoke_arg::kind::null_value;
            pos      = next + 7;
        }
        req.args.push_back(std::move(arg));
    }
    return req;
}

std::wstring variant_to_xml(const NPVariant& value)
{
    if (NPVARIANT_IS_VOID(value) || NPVARIANT_IS_NULL(value))
        return L"<null/>";
    if (NPVARIANT_IS_BOOLEAN(value))
        return NPVARIANT_TO_BOOLEAN(value) ? L"<true/>" : L"<false/>";
    if (NPVARIANT_IS_INT32(value))
        return L"<number>" + std::to_wstring(NPVARIANT_TO_INT32(value)) + L"</number>";
    if (NPVARIANT_IS_DOUBLE(value)) {
        std::wostringstream ss;
        ss << NPVARIANT_TO_DOUBLE(value);
        return L"<number>" + ss.str() + L"</number>";
    }
    if (NPVARIANT_IS_STRING(value)) {
        const auto& str = NPVARIANT_TO_STRING(value);
        std::string utf8(str.UTF8Characters, str.UTF8Characters + str.UTF8Length);
        if (utf8.size() >= 1 && (utf8[0] == '<' ))
            return u16(utf8);
        return L"<string>" + xml_escape(u16(utf8)) + L"</string>";
    }
    return L"<null/>";
}

std::string variant_to_utf8(const NPVariant& value)
{
    if (NPVARIANT_IS_STRING(value)) {
        const auto& str = NPVARIANT_TO_STRING(value);
        return std::string(str.UTF8Characters, str.UTF8Characters + str.UTF8Length);
    }
    if (NPVARIANT_IS_INT32(value))
        return std::to_string(NPVARIANT_TO_INT32(value));
    if (NPVARIANT_IS_DOUBLE(value))
        return std::to_string(NPVARIANT_TO_DOUBLE(value));
    if (NPVARIANT_IS_BOOLEAN(value))
        return NPVARIANT_TO_BOOLEAN(value) ? "true" : "false";
    return {};
}

} // namespace

std::wstring url_from_path(const std::wstring& path)
{
    boost::filesystem::path abs = boost::filesystem::absolute(boost::filesystem::path(path));
    auto                    utf8 = abs.generic_string();
    if (utf8.empty() || utf8[0] != '/')
        utf8.insert(utf8.begin(), '/');
    return u16(std::string("file://") + percent_encode_path(utf8));
}

std::string find_flash_plugin_path()
{
    if (const char* env = std::getenv("CASPARCG_FLASH_PLUGIN")) {
        if (boost::filesystem::exists(env))
            return env;
    }

    const std::vector<std::string> candidates = {
        u8(env::initial_folder()) + "libflashplayer.so",
        u8(env::initial_folder()) + "../third_party/adobe-flash-linux/npapi/libflashplayer.so",
        "libflashplayer.so",
        "/usr/lib/adobe-flashplugin/libflashplayer.so",
        "/usr/lib/flashplugin-installer/libflashplayer.so",
        "/usr/lib64/flash-plugin/libflashplayer.so",
    };

    for (const auto& candidate : candidates) {
        if (boost::filesystem::exists(candidate))
            return boost::filesystem::absolute(candidate).string();
    }

    const auto bundled = boost::filesystem::path(u8(env::initial_folder())) /
                         "../third_party/adobe-flash-linux/npapi/libflashplayer.so";
    if (boost::filesystem::exists(bundled))
        return boost::filesystem::canonical(bundled).string();

    return {};
}

struct flash_npapi_host::impl
{
    struct np_object
    {
        NPObject     object;
        impl*        host     = nullptr;
        enum class kind
        {
            window,
            element
        } type = kind::window;
    };

    struct timer_entry
    {
        uint32_t                                           id       = 0;
        uint32_t                                           interval = 0;
        bool                                               repeat   = false;
        std::chrono::steady_clock::time_point              next{};
        void (*func)(NPP, uint32_t) = nullptr;
    };

    struct async_call
    {
        void (*func)(void*) = nullptr;
        void* user          = nullptr;
    };

    struct owned_stream
    {
        NPStream          stream{};
        std::vector<char> data;
        std::string       url;
        std::string       headers;
        void*             notify = nullptr;
        bool              notify_plugin = false;
    };

    std::function<std::wstring()> print_ = [] { return std::wstring(L"flash-player"); };
    std::wstring                  movie_url_;
    std::string                   movie_url_u8_;
    int                           width_  = 0;
    int                           height_ = 0;

    NPPluginFuncs&   plugin_funcs() { return runtime().plugin_funcs; }
    NPNetscapeFuncs& browser_funcs() { return caspar::flash::browser_funcs(); }
    NPP_t             instance_{};
    NPWindow          window_{};
    NPSetWindowCallbackStruct ws_info_{};

    Display* display_  = nullptr;
    int      screen_   = 0;
    Visual*  visual_   = nullptr;
    Colormap colormap_ = 0;
    int      depth_    = 24;
    Window   xwindow_  = 0;
    Pixmap   pixmap_   = 0;
    GC       gc_       = nullptr;
    bool     windowless_ = true;

    NPObject* window_object_  = nullptr;
    NPObject* element_object_ = nullptr;
    NPObject* plugin_object_  = nullptr;

    std::vector<timer_entry>           timers_;
    std::vector<async_call>            async_calls_;
    uint32_t                           next_timer_id_ = 1;
    uint32_t                           fps_interval_  = 0;

    bool invalid_rect_     = true;
    bool ready_to_render_  = false;
    bool is_empty_         = true;
    bool call_successful_  = false;
    bool plugin_loaded_    = false;

    std::vector<std::uint8_t> framebuffer_;

    static impl* from_npp(NPP npp) { return npp ? static_cast<impl*>(npp->ndata) : nullptr; }

    std::wstring print() const { return print_(); }

    identifier* intern(const std::string& name) { return intern_global(name); }

    static NPObject* allocate_object(NPP npp, NPClass* aClass);
    static void      deallocate_object(NPObject* npobj);
    static void      invalidate_object(NPObject* npobj);
    static bool      has_method(NPObject* npobj, NPIdentifier name);
    static bool      invoke_method(NPObject* npobj, NPIdentifier name, const NPVariant* args, uint32_t argCount, NPVariant* result);
    static bool      invoke_default(NPObject* npobj, const NPVariant* args, uint32_t argCount, NPVariant* result);
    static bool      has_property(NPObject* npobj, NPIdentifier name);
    static bool      get_property(NPObject* npobj, NPIdentifier name, NPVariant* result);
    static bool      set_property(NPObject* npobj, NPIdentifier name, const NPVariant* value);

    static NPClass window_class_;
    static NPClass element_class_;

    void handle_external_call(const std::string& name, const NPVariant* args, uint32_t argCount)
    {
        std::wstring payload = u16(name);
        for (uint32_t i = 0; i < argCount; ++i) {
            payload += L" ";
            payload += u16(variant_to_utf8(args[i]));
        }

        if (name.find("DisplayedTemplate") != std::string::npos) {
            ready_to_render_ = true;
        } else if (name.find("OnCommand") != std::string::npos) {
            CASPAR_LOG(debug) << print() << L" [command]      " << payload;
            call_successful_ = true;
        } else if (name.find("Activity") != std::string::npos) {
            CASPAR_LOG(debug) << print() << L" [activity]     " << payload;
            if (payload.find(L"Command recieved") != std::wstring::npos ||
                payload.find(L"Command received") != std::wstring::npos)
                call_successful_ = true;
        } else if (name.find("OnNotify") != std::string::npos) {
            CASPAR_LOG(info) << print() << L" [notification] " << payload;
        } else if (name.find("IsEmpty") != std::string::npos) {
            CASPAR_LOG(debug) << print() << L" Empty.";
            is_empty_ = true;
        } else if (name.find("OnError") != std::string::npos) {
            if (payload.find(L"No template playing on layer") != std::wstring::npos)
                CASPAR_LOG(info) << print() << L" [info]        " << payload;
            else
                CASPAR_LOG(error) << print() << L" [error]        " << payload;
        } else if (name.find("OnDebug") != std::string::npos) {
            CASPAR_LOG(debug) << print() << L" [debug]        " << payload;
        } else {
            CASPAR_LOG(debug) << print() << L" [external]     " << payload;
        }
    }

    void deliver_stream(const std::string& url, void* notifyData, bool notify)
    {
        const auto resolved = resolve_url(movie_url_u8_, url);
        const auto path     = file_url_to_path(resolved);
        std::vector<char> bytes;
        if (!read_file_bytes(path, bytes)) {
            CASPAR_LOG(warning) << print() << L" Failed to open " << u16(path);
            if (notify && plugin_funcs().urlnotify)
                plugin_funcs().urlnotify(&instance_, resolved.c_str(), NPRES_NETWORK_ERR, notifyData);
            return;
        }

        owned_stream owned;
        owned.url            = resolved;
        owned.data           = std::move(bytes);
        owned.notify         = notifyData;
        owned.notify_plugin  = notify;
        owned.headers        = "HTTP/1.1 200 OK\r\nContent-Type: application/x-shockwave-flash\r\n\r\n";
        owned.stream.url     = owned.url.c_str();
        owned.stream.end     = static_cast<uint32_t>(owned.data.size());
        owned.stream.headers = owned.headers.c_str();
        owned.stream.notifyData = notifyData;
        owned.stream.ndata      = this;

        uint16_t stype = NP_NORMAL;
        if (plugin_funcs().newstream)
            plugin_funcs().newstream(&instance_, "application/x-shockwave-flash", &owned.stream, 0, &stype);

        size_t offset = 0;
        while (offset < owned.data.size()) {
            int32_t ready = 4096;
            if (plugin_funcs().writeready)
                ready = plugin_funcs().writeready(&instance_, &owned.stream);
            if (ready <= 0)
                ready = 4096;
            const int32_t chunk = static_cast<int32_t>(
                std::min(static_cast<size_t>(ready), owned.data.size() - offset));
            if (plugin_funcs().write)
                plugin_funcs().write(&instance_, &owned.stream, static_cast<int32_t>(offset), chunk, owned.data.data() + offset);
            offset += static_cast<size_t>(chunk);
        }

        if (stype == NP_ASFILE && plugin_funcs().asfile)
            plugin_funcs().asfile(&instance_, &owned.stream, path.c_str());

        if (plugin_funcs().destroystream)
            plugin_funcs().destroystream(&instance_, &owned.stream, NPRES_DONE);
        if (notify && plugin_funcs().urlnotify)
            plugin_funcs().urlnotify(&instance_, resolved.c_str(), NPRES_DONE, notifyData);
    }

    bool invoke_plugin(const std::string& method, const std::vector<NPVariant>& args, NPVariant& result)
    {
        VOID_TO_NPVARIANT(result);
        if (!plugin_object_) {
            NPObject* obj = nullptr;
            if (plugin_funcs().getvalue &&
                plugin_funcs().getvalue(&instance_, NPPVpluginScriptableNPObject, &obj) == NPERR_NO_ERROR)
                plugin_object_ = obj;
        }
        if (!plugin_object_ || !browser_funcs().invoke)
            return false;
        auto* ident = intern(method);
        return browser_funcs().invoke(&instance_, plugin_object_, ident, args.empty() ? nullptr : args.data(),
                                     static_cast<uint32_t>(args.size()), &result);
    }

    bool call_function_xml(const std::wstring& request, std::wstring& result)
    {
        const auto utf8 = u8(request);
        NPVariant  arg;
        STRINGN_TO_NPVARIANT(utf8.c_str(), static_cast<uint32_t>(utf8.size()), arg);
        std::vector<NPVariant> args{arg};
        NPVariant              ret;
        VOID_TO_NPVARIANT(ret);
        const bool ok = invoke_plugin("CallFunction", args, ret);
        if (ok) {
            result = variant_to_xml(ret);
            if (browser_funcs().releasevariantvalue)
                browser_funcs().releasevariantvalue(&ret);
            return true;
        }
        return false;
    }

    bool call_parsed_invoke(const std::wstring& request, std::wstring& result)
    {
        const auto parsed = parse_invoke(request);
        if (parsed.name.empty())
            return false;

        std::vector<std::string> utf8_storage;
        utf8_storage.reserve(parsed.args.size());
        std::vector<NPVariant> args;
        args.resize(parsed.args.size());
        for (size_t i = 0; i < parsed.args.size(); ++i) {
            const auto& src = parsed.args[i];
            if (src.type == invoke_arg::kind::number) {
                DOUBLE_TO_NPVARIANT(src.number, args[i]);
            } else if (src.type == invoke_arg::kind::boolean) {
                BOOLEAN_TO_NPVARIANT(src.boolean, args[i]);
            } else if (src.type == invoke_arg::kind::string) {
                utf8_storage.push_back(u8(src.string));
                STRINGN_TO_NPVARIANT(utf8_storage.back().c_str(), static_cast<uint32_t>(utf8_storage.back().size()),
                                     args[i]);
            } else {
                NULL_TO_NPVARIANT(args[i]);
            }
        }

        NPVariant ret;
        VOID_TO_NPVARIANT(ret);
        const bool ok = invoke_plugin(u8(parsed.name), args, ret);
        if (!ok)
            return false;
        result = variant_to_xml(ret);
        if (browser_funcs().releasevariantvalue)
            browser_funcs().releasevariantvalue(&ret);
        return true;
    }

    void pump_timers()
    {
        const auto now = std::chrono::steady_clock::now();
        for (auto& timer : timers_) {
            if (!timer.func)
                continue;
            if (now >= timer.next) {
                timer.func(&instance_, timer.id);
                if (timer.repeat)
                    timer.next = now + std::chrono::milliseconds(timer.interval ? timer.interval : 1);
                else
                    timer.func = nullptr;
            }
        }
        timers_.erase(std::remove_if(timers_.begin(), timers_.end(), [](const timer_entry& t) { return t.func == nullptr; }),
                      timers_.end());
    }

    void pump_async()
    {
        auto calls = std::move(async_calls_);
        async_calls_.clear();
        for (auto& call : calls) {
            if (call.func)
                call.func(call.user);
        }
    }

    void pump_x11()
    {
        if (!display_)
            return;
        while (XPending(display_)) {
            XEvent ev;
            XNextEvent(display_, &ev);
            if (plugin_funcs().event)
                plugin_funcs().event(&instance_, &ev);
        }
    }

    void expose()
    {
        if (!plugin_funcs().event || !display_)
            return;
        XGraphicsExposeEvent expose{};
        expose.type       = GraphicsExpose;
        expose.serial     = 0;
        expose.send_event = True;
        expose.display    = display_;
        expose.drawable   = windowless_ ? pixmap_ : xwindow_;
        expose.x          = 0;
        expose.y          = 0;
        expose.width      = width_;
        expose.height     = height_;
        expose.count      = 0;
        expose.major_code = 0;
        expose.minor_code = 0;
        plugin_funcs().event(&instance_, &expose);
        XSync(display_, False);
    }

    bool capture(std::uint8_t* bgra, int width, int height)
    {
        if (!display_ || !bgra)
            return false;
        const Drawable drawable = windowless_ ? pixmap_ : xwindow_;
        XImage* image = XGetImage(display_, drawable, 0, 0, static_cast<unsigned>(width), static_cast<unsigned>(height),
                                  AllPlanes, ZPixmap);
        if (!image)
            return false;

        const unsigned long rmask = visual_ ? visual_->red_mask : 0x00FF0000;
        const unsigned long gmask = visual_ ? visual_->green_mask : 0x0000FF00;
        const unsigned long bmask = visual_ ? visual_->blue_mask : 0x000000FF;
        unsigned long       amask = 0;
        if (image->bits_per_pixel == 32)
            amask = ~(rmask | gmask | bmask) & 0xFFFFFFFFul;

        auto shift_of = [](unsigned long mask) {
            int shift = 0;
            if (!mask)
                return 0;
            while (((mask >> shift) & 1ul) == 0)
                ++shift;
            return shift;
        };
        const int rshift = shift_of(rmask);
        const int gshift = shift_of(gmask);
        const int bshift = shift_of(bmask);
        const int ashift = shift_of(amask);

        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const unsigned long pixel = XGetPixel(image, x, y);
                const auto          r     = static_cast<std::uint8_t>((pixel & rmask) >> rshift);
                const auto          g     = static_cast<std::uint8_t>((pixel & gmask) >> gshift);
                const auto          b     = static_cast<std::uint8_t>((pixel & bmask) >> bshift);
                std::uint8_t        a     = 255;
                if (amask)
                    a = static_cast<std::uint8_t>((pixel & amask) >> ashift);
                else if (r == 0 && g == 0 && b == 0)
                    a = 0;
                const int idx     = (y * width + x) * 4;
                bgra[idx + 0]     = b;
                bgra[idx + 1]     = g;
                bgra[idx + 2]     = r;
                bgra[idx + 3]     = a;
            }
        }
        XDestroyImage(image);
        return true;
    }

    bool setup_x11()
    {
        XInitThreads();
        if (!std::getenv("DISPLAY"))
            setenv("DISPLAY", ":0", 0);

        void* gtk = dlopen("libgtk-x11-2.0.so.0", RTLD_LAZY);
        if (gtk) {
            using gtk_init_fn = void (*)(int*, char***);
            auto gtk_init     = reinterpret_cast<gtk_init_fn>(dlsym(gtk, "gtk_init"));
            if (gtk_init)
                gtk_init(nullptr, nullptr);
        }
        display_ = XOpenDisplay(nullptr);
        if (!display_) {
            CASPAR_LOG(error) << L"Failed to open X11 display for Flash. Set DISPLAY or start Xvfb.";
            return false;
        }
        screen_ = DefaultScreen(display_);

        XVisualInfo templ{};
        templ.screen = screen_;
        templ.depth  = 32;
        templ.c_class = TrueColor;
        int n = 0;
        XVisualInfo* infos = XGetVisualInfo(display_, VisualScreenMask | VisualDepthMask | VisualClassMask, &templ, &n);
        if (infos && n > 0) {
            visual_ = infos[0].visual;
            depth_  = infos[0].depth;
            XFree(infos);
        } else {
            visual_ = DefaultVisual(display_, screen_);
            depth_  = DefaultDepth(display_, screen_);
        }
        colormap_ = XCreateColormap(display_, RootWindow(display_, screen_), visual_, AllocNone);

        XSetWindowAttributes attrs{};
        attrs.colormap         = colormap_;
        attrs.background_pixel = 0;
        attrs.border_pixel     = 0;
        attrs.event_mask       = ExposureMask | StructureNotifyMask;
        xwindow_ = XCreateWindow(display_, RootWindow(display_, screen_), 0, 0, static_cast<unsigned>(width_),
                                 static_cast<unsigned>(height_), 0, depth_, InputOutput, visual_,
                                 CWColormap | CWBackPixel | CWBorderPixel | CWEventMask, &attrs);
        pixmap_  = XCreatePixmap(display_, xwindow_, static_cast<unsigned>(width_), static_cast<unsigned>(height_),
                                static_cast<unsigned>(depth_));
        gc_      = XCreateGC(display_, pixmap_, 0, nullptr);
        XSetForeground(display_, gc_, 0);
        XFillRectangle(display_, pixmap_, gc_, 0, 0, static_cast<unsigned>(width_), static_cast<unsigned>(height_));
        XMapWindow(display_, xwindow_);
        XSync(display_, False);
        return true;
    }

    void fill_browser_funcs()
    {
        std::memset(&browser_funcs(), 0, sizeof(browser_funcs()));
        browser_funcs().size    = sizeof(NPNetscapeFuncs);
        browser_funcs().version = (NP_VERSION_MAJOR << 8) | NP_VERSION_MINOR;

        browser_funcs().geturl = [](NPP npp, const char* url, const char*) -> NPError {
            auto* host = from_npp(npp);
            if (!host || !url)
                return NPERR_INVALID_PARAM;
            host->deliver_stream(url, nullptr, false);
            return NPERR_NO_ERROR;
        };
        browser_funcs().posturl = [](NPP, const char*, const char*, uint32_t, const char*, NPBool) -> NPError {
            return NPERR_GENERIC_ERROR;
        };
        browser_funcs().requestread = [](NPStream*, NPByteRange*) -> NPError { return NPERR_GENERIC_ERROR; };
        browser_funcs().newstream   = [](NPP, NPMIMEType, const char*, NPStream**) -> NPError { return NPERR_GENERIC_ERROR; };
        browser_funcs().write       = [](NPP, NPStream*, int32_t, void*) -> int32_t { return 0; };
        browser_funcs().destroystream = [](NPP, NPStream*, NPReason) -> NPError { return NPERR_NO_ERROR; };
        browser_funcs().status        = [](NPP npp, const char* message) {
            auto* host = from_npp(npp);
            if (host && message)
                CASPAR_LOG(debug) << host->print() << L" " << u16(message);
        };
        browser_funcs().uagent = [](NPP) -> const char* {
            return "Mozilla/5.0 (X11; Linux x86_64) CasparCG Flash Host";
        };
        browser_funcs().memalloc = [](uint32_t size) -> void* { return std::malloc(size); };
        browser_funcs().memfree  = [](void* ptr) { std::free(ptr); };
        browser_funcs().memflush = [](uint32_t) -> uint32_t { return 0; };
        browser_funcs().reloadplugins = [](NPBool) {};
        browser_funcs().getJavaEnv    = []() -> void* { return nullptr; };
        browser_funcs().getJavaPeer   = [](NPP) -> void* { return nullptr; };
        browser_funcs().geturlnotify  = [](NPP npp, const char* url, const char*, void* notifyData) -> NPError {
            auto* host = from_npp(npp);
            if (!host || !url)
                return NPERR_INVALID_PARAM;
            host->deliver_stream(url, notifyData, true);
            return NPERR_NO_ERROR;
        };
        browser_funcs().posturlnotify = [](NPP, const char*, const char*, uint32_t, const char*, NPBool, void*) -> NPError {
            return NPERR_GENERIC_ERROR;
        };
        browser_funcs().getvalue = [](NPP npp, NPNVariable variable, void* value) -> NPError {
            auto* host = from_npp(npp);
            if (!host || !value)
                return NPERR_INVALID_PARAM;
            switch (variable) {
                case NPNVxDisplay:
                    *static_cast<Display**>(value) = host->display_;
                    return NPERR_NO_ERROR;
                case NPNVjavascriptEnabledBool:
                case NPNVSupportsWindowless:
                case NPNVSupportsXEmbedBool:
                    *static_cast<NPBool*>(value) = 1;
                    return NPERR_NO_ERROR;
                case NPNVasdEnabledBool:
                case NPNVisOfflineBool:
                case NPNVprivateModeBool:
                    *static_cast<NPBool*>(value) = 0;
                    return NPERR_NO_ERROR;
                case NPNVToolkit:
                    *static_cast<NPNToolkitType*>(value) = NPNVGtk2;
                    return NPERR_NO_ERROR;
                case NPNVWindowNPObject:
                    host->browser_funcs().retainobject(host->window_object_);
                    *static_cast<NPObject**>(value) = host->window_object_;
                    return NPERR_NO_ERROR;
                case NPNVPluginElementNPObject:
                    host->browser_funcs().retainobject(host->element_object_);
                    *static_cast<NPObject**>(value) = host->element_object_;
                    return NPERR_NO_ERROR;
                default:
                    return NPERR_GENERIC_ERROR;
            }
        };
        browser_funcs().setvalue = [](NPP npp, NPPVariable variable, void* value) -> NPError {
            auto* host = from_npp(npp);
            if (!host)
                return NPERR_INVALID_INSTANCE_ERROR;
            if (variable == NPPVpluginWindowBool)
                host->windowless_ = value == nullptr;
            if (variable == NPPVpluginTransparentBool)
                return NPERR_NO_ERROR;
            return NPERR_NO_ERROR;
        };
        browser_funcs().invalidaterect = [](NPP npp, NPRect*) {
            auto* host = from_npp(npp);
            if (host)
                host->invalid_rect_ = true;
        };
        browser_funcs().invalidateregion = [](NPP npp, NPRegion) {
            auto* host = from_npp(npp);
            if (host)
                host->invalid_rect_ = true;
        };
        browser_funcs().forceredraw = [](NPP npp) {
            auto* host = from_npp(npp);
            if (host) {
                host->invalid_rect_ = true;
                host->expose();
            }
        };
        browser_funcs().getstringidentifier = [](const NPUTF8* name) -> NPIdentifier {
            static impl* last = nullptr;
            (void)last;
            // Identifiers are interned per host through the current instance stored in TLS-like global.
            return current_host() ? current_host()->intern(name ? name : "") : nullptr;
        };
        browser_funcs().getstringidentifiers = [](const NPUTF8** names, int32_t nameCount, NPIdentifier* ids) {
            auto* host = current_host();
            if (!host || !names || !ids)
                return;
            for (int32_t i = 0; i < nameCount; ++i)
                ids[i] = host->intern(names[i] ? names[i] : "");
        };
        browser_funcs().getintidentifier = [](int32_t intid) -> NPIdentifier {
            auto* host = current_host();
            return host ? host->intern("#" + std::to_string(intid)) : nullptr;
        };
        browser_funcs().identifierisstring = [](NPIdentifier identifier) -> bool {
            auto* id = static_cast<identifier*>(identifier);
            return id && (id->name.empty() || id->name[0] != '#');
        };
        browser_funcs().utf8fromidentifier = [](NPIdentifier identifier) -> NPUTF8* {
            auto* id = static_cast<identifier*>(identifier);
            if (!id)
                return nullptr;
            auto* copy = static_cast<char*>(std::malloc(id->name.size() + 1));
            std::memcpy(copy, id->name.c_str(), id->name.size() + 1);
            return copy;
        };
        browser_funcs().intfromidentifier = [](NPIdentifier identifier) -> int32_t {
            auto* id = static_cast<identifier*>(identifier);
            if (!id || id->name.empty() || id->name[0] != '#')
                return 0;
            return std::atoi(id->name.c_str() + 1);
        };
        browser_funcs().createobject = [](NPP npp, NPClass* aClass) -> NPObject* { return allocate_object(npp, aClass); };
        browser_funcs().retainobject = [](NPObject* obj) -> NPObject* {
            if (obj)
                ++obj->referenceCount;
            return obj;
        };
        browser_funcs().releaseobject = [](NPObject* obj) {
            if (!obj)
                return;
            if (--obj->referenceCount == 0)
                deallocate_object(obj);
        };
        browser_funcs().invoke = [](NPP npp, NPObject* obj, NPIdentifier methodName, const NPVariant* args, uint32_t argCount,
                                   NPVariant* result) -> bool {
            if (!obj || !obj->_class || !obj->_class->invoke)
                return false;
            return obj->_class->invoke(obj, methodName, args, argCount, result);
        };
        browser_funcs().invokeDefault = [](NPP, NPObject* obj, const NPVariant* args, uint32_t argCount, NPVariant* result) -> bool {
            if (!obj || !obj->_class || !obj->_class->invokeDefault)
                return false;
            return obj->_class->invokeDefault(obj, args, argCount, result);
        };
        browser_funcs().evaluate = [](NPP, NPObject*, NPString*, NPVariant* result) -> bool {
            if (result)
                VOID_TO_NPVARIANT(*result);
            return false;
        };
        browser_funcs().getproperty = [](NPP, NPObject* obj, NPIdentifier propertyName, NPVariant* result) -> bool {
            if (!obj || !obj->_class || !obj->_class->getProperty)
                return false;
            return obj->_class->getProperty(obj, propertyName, result);
        };
        browser_funcs().setproperty = [](NPP, NPObject* obj, NPIdentifier propertyName, const NPVariant* value) -> bool {
            if (!obj || !obj->_class || !obj->_class->setProperty)
                return false;
            return obj->_class->setProperty(obj, propertyName, value);
        };
        browser_funcs().removeproperty = [](NPP, NPObject*, NPIdentifier) -> bool { return false; };
        browser_funcs().hasproperty    = [](NPP, NPObject* obj, NPIdentifier propertyName) -> bool {
            if (!obj || !obj->_class || !obj->_class->hasProperty)
                return false;
            return obj->_class->hasProperty(obj, propertyName);
        };
        browser_funcs().hasmethod = [](NPP, NPObject* obj, NPIdentifier methodName) -> bool {
            if (!obj || !obj->_class || !obj->_class->hasMethod)
                return false;
            return obj->_class->hasMethod(obj, methodName);
        };
        browser_funcs().releasevariantvalue = [](NPVariant* variant) {
            if (!variant)
                return;
            if (NPVARIANT_IS_STRING(*variant) && variant->value.stringValue.UTF8Characters)
                std::free(const_cast<NPUTF8*>(variant->value.stringValue.UTF8Characters));
            else if (NPVARIANT_IS_OBJECT(*variant) && variant->value.objectValue)
                browser_release(variant->value.objectValue);
            VOID_TO_NPVARIANT(*variant);
        };
        browser_funcs().setexception = [](NPObject*, const NPUTF8* message) {
            if (message)
                CASPAR_LOG(warning) << L"Flash NPAPI exception: " << u16(message);
        };
        browser_funcs().pushpopupsenabledstate = [](NPP, NPBool) {};
        browser_funcs().poppopupsenabledstate  = [](NPP) {};
        browser_funcs().enumerate              = [](NPP, NPObject*, NPIdentifier**, uint32_t* count) -> bool {
            if (count)
                *count = 0;
            return false;
        };
        browser_funcs().pluginthreadasynccall = [](NPP npp, void (*func)(void*), void* userData) {
            auto* host = from_npp(npp);
            if (host)
                host->async_calls_.push_back({func, userData});
        };
        browser_funcs().construct = [](NPP, NPObject*, const NPVariant*, uint32_t, NPVariant*) -> bool { return false; };
        browser_funcs().scheduletimer = [](NPP npp, uint32_t interval, NPBool repeat, void (*timerFunc)(NPP, uint32_t)) -> uint32_t {
            auto* host = from_npp(npp);
            if (!host || !timerFunc)
                return 0;
            timer_entry entry;
            entry.id       = host->next_timer_id_++;
            entry.interval = interval;
            entry.repeat   = repeat;
            entry.func     = timerFunc;
            entry.next     = std::chrono::steady_clock::now() + std::chrono::milliseconds(interval);
            if (repeat && interval > 0)
                host->fps_interval_ = interval;
            host->timers_.push_back(entry);
            return entry.id;
        };
        browser_funcs().unscheduletimer = [](NPP npp, uint32_t timerID) {
            auto* host = from_npp(npp);
            if (!host)
                return;
            for (auto& timer : host->timers_) {
                if (timer.id == timerID)
                    timer.func = nullptr;
            }
        };
    }

    static impl*& current_host()
    {
        static thread_local impl* host = nullptr;
        return host;
    }

    static void browser_release(NPObject* obj)
    {
        if (!obj)
            return;
        if (--obj->referenceCount == 0)
            deallocate_object(obj);
    }

    bool load_plugin()
    {
        const auto path = find_flash_plugin_path();
        if (path.empty()) {
            CASPAR_LOG(error) << L"libflashplayer.so not found. Set CASPARCG_FLASH_PLUGIN.";
            return false;
        }

        auto& rt = runtime();
        if (!rt.initialized) {
            rt.lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!rt.lib) {
                CASPAR_LOG(error) << L"Failed to load Flash plugin " << u16(path) << L": " << u16(dlerror());
                return false;
            }

            rt.initialize = reinterpret_cast<NP_InitializeFunc>(dlsym(rt.lib, "NP_Initialize"));
            rt.shutdown   = reinterpret_cast<NP_ShutdownFunc>(dlsym(rt.lib, "NP_Shutdown"));
            if (!rt.initialize) {
                CASPAR_LOG(error) << L"NP_Initialize missing in " << u16(path);
                return false;
            }

            fill_browser_funcs();
            std::memset(&rt.plugin_funcs, 0, sizeof(rt.plugin_funcs));
            rt.plugin_funcs.size = sizeof(NPPluginFuncs);

            current_host()    = this;
            const NPError err = rt.initialize(&browser_funcs(), &rt.plugin_funcs);
            if (err != NPERR_NO_ERROR) {
                CASPAR_LOG(error) << L"NP_Initialize failed: " << err;
                return false;
            }
            rt.initialized = true;
            CASPAR_LOG(info) << L"Loaded Adobe Flash NPAPI plugin from " << u16(path);
        }

        ++rt.refs;
        plugin_loaded_ = true;
        return true;
    }

    bool create_instance()
    {
        window_object_  = allocate_object(&instance_, &window_class_);
        element_object_ = allocate_object(&instance_, &element_class_);
        static_cast<np_object*>(static_cast<void*>(window_object_))->host  = this;
        static_cast<np_object*>(static_cast<void*>(element_object_))->host = this;
        static_cast<np_object*>(static_cast<void*>(window_object_))->type  = np_object::kind::window;
        static_cast<np_object*>(static_cast<void*>(element_object_))->type = np_object::kind::element;

        instance_.ndata = this;
        instance_.pdata = nullptr;

        std::string movie = movie_url_u8_;
        char        movie_buf[4096];
        std::snprintf(movie_buf, sizeof(movie_buf), "%s", movie.c_str());
        char* argn[] = {const_cast<char*>("movie"),
                        const_cast<char*>("src"),
                        const_cast<char*>("wmode"),
                        const_cast<char*>("quality"),
                        const_cast<char*>("scale"),
                        const_cast<char*>("allowScriptAccess"),
                        const_cast<char*>("play"),
                        const_cast<char*>("loop"),
                        const_cast<char*>("menu"),
                        const_cast<char*>("allowFullScreen"),
                        const_cast<char*>("bgcolor")};
        char* argv[] = {movie_buf,
                        movie_buf,
                        const_cast<char*>("transparent"),
                        const_cast<char*>("best"),
                        const_cast<char*>("exactfit"),
                        const_cast<char*>("always"),
                        const_cast<char*>("true"),
                        const_cast<char*>("true"),
                        const_cast<char*>("false"),
                        const_cast<char*>("false"),
                        const_cast<char*>("#000000")};

        current_host() = this;
        NPError err    = plugin_funcs().newp(const_cast<char*>("application/x-shockwave-flash"), &instance_, NP_EMBED, 11,
                                          argn, argv, nullptr);
        if (err != NPERR_NO_ERROR) {
            CASPAR_LOG(error) << print() << L" NPP_New failed: " << err;
            return false;
        }

        NPBool windowed = 0;
        if (plugin_funcs().getvalue)
            plugin_funcs().getvalue(&instance_, NPPVpluginWindowBool, &windowed);
        windowless_ = windowed == 0;

        ws_info_.type     = NP_SETWINDOW;
        ws_info_.display  = display_;
        ws_info_.visual   = visual_;
        ws_info_.colormap = colormap_;
        ws_info_.depth    = static_cast<unsigned int>(depth_);

        window_.window  = windowless_ ? reinterpret_cast<void*>(pixmap_) : reinterpret_cast<void*>(xwindow_);
        window_.x       = 0;
        window_.y       = 0;
        window_.width   = static_cast<uint32_t>(width_);
        window_.height  = static_cast<uint32_t>(height_);
        window_.clipRect.top    = 0;
        window_.clipRect.left   = 0;
        window_.clipRect.bottom = static_cast<uint16_t>(height_);
        window_.clipRect.right  = static_cast<uint16_t>(width_);
        window_.ws_info         = &ws_info_;
        window_.type            = windowless_ ? NPWindowTypeDrawable : NPWindowTypeWindow;

        if (plugin_funcs().setwindow)
            plugin_funcs().setwindow(&instance_, &window_);

        deliver_stream(movie_url_u8_, nullptr, true);
        ready_to_render_ = true;
        is_empty_        = false;
        expose();
        return true;
    }
};

NPClass flash_npapi_host::impl::window_class_ = {
    NP_CLASS_STRUCT_VERSION,
    &flash_npapi_host::impl::allocate_object,
    &flash_npapi_host::impl::deallocate_object,
    &flash_npapi_host::impl::invalidate_object,
    &flash_npapi_host::impl::has_method,
    &flash_npapi_host::impl::invoke_method,
    &flash_npapi_host::impl::invoke_default,
    &flash_npapi_host::impl::has_property,
    &flash_npapi_host::impl::get_property,
    &flash_npapi_host::impl::set_property,
    nullptr,
    nullptr,
    nullptr};

NPClass flash_npapi_host::impl::element_class_ = flash_npapi_host::impl::window_class_;

NPObject* flash_npapi_host::impl::allocate_object(NPP, NPClass* aClass)
{
    auto* obj              = new np_object();
    obj->object._class     = aClass;
    obj->object.referenceCount = 1;
    obj->host              = current_host();
    return &obj->object;
}

void flash_npapi_host::impl::deallocate_object(NPObject* npobj) { delete static_cast<np_object*>(static_cast<void*>(npobj)); }

void flash_npapi_host::impl::invalidate_object(NPObject*) {}

bool flash_npapi_host::impl::has_method(NPObject*, NPIdentifier) { return true; }

bool flash_npapi_host::impl::invoke_method(NPObject* npobj,
                                           NPIdentifier name,
                                           const NPVariant* args,
                                           uint32_t argCount,
                                           NPVariant* result)
{
    auto* obj  = static_cast<np_object*>(static_cast<void*>(npobj));
    auto* host = obj ? obj->host : current_host();
    auto* id   = static_cast<identifier*>(name);
    if (result)
        NULL_TO_NPVARIANT(*result);
    if (!host || !id)
        return false;
    if (obj->type == np_object::kind::window)
        host->handle_external_call(id->name, args, argCount);
    if (result)
        NULL_TO_NPVARIANT(*result);
    return true;
}

bool flash_npapi_host::impl::invoke_default(NPObject* npobj, const NPVariant* args, uint32_t argCount, NPVariant* result)
{
    auto* obj  = static_cast<np_object*>(static_cast<void*>(npobj));
    auto* host = obj ? obj->host : current_host();
    if (result)
        NULL_TO_NPVARIANT(*result);
    if (!host || argCount == 0)
        return false;
    host->handle_external_call(variant_to_utf8(args[0]), argCount > 1 ? args + 1 : nullptr, argCount > 1 ? argCount - 1 : 0);
    return true;
}

bool flash_npapi_host::impl::has_property(NPObject*, NPIdentifier) { return true; }

bool flash_npapi_host::impl::get_property(NPObject* npobj, NPIdentifier name, NPVariant* result)
{
    auto* obj  = static_cast<np_object*>(static_cast<void*>(npobj));
    auto* host = obj ? obj->host : current_host();
    auto* id   = static_cast<identifier*>(name);
    if (!result)
        return false;
    VOID_TO_NPVARIANT(*result);
    if (!host || !id)
        return false;

    auto set_string = [&](const std::string& value) {
        auto* copy = static_cast<char*>(std::malloc(value.size() + 1));
        std::memcpy(copy, value.c_str(), value.size() + 1);
        STRINGN_TO_NPVARIANT(copy, static_cast<uint32_t>(value.size()), *result);
    };

    if (id->name == "src" || id->name == "movie")
        set_string(host->movie_url_u8_);
    else if (id->name == "wmode")
        set_string("transparent");
    else if (id->name == "quality")
        set_string("best");
    else if (id->name == "scale")
        set_string("exactfit");
    else if (id->name == "allowScriptAccess")
        set_string("always");
    else if (id->name == "location" || id->name == "href")
        set_string(host->movie_url_u8_);
    else
        NULL_TO_NPVARIANT(*result);
    return true;
}

bool flash_npapi_host::impl::set_property(NPObject*, NPIdentifier, const NPVariant*) { return true; }

flash_npapi_host::flash_npapi_host(const std::wstring& movie_url, int width, int height)
    : impl_(new impl)
{
    impl_->movie_url_    = movie_url;
    impl_->movie_url_u8_ = u8(movie_url);
    impl_->width_        = width;
    impl_->height_       = height;
    impl_->framebuffer_.assign(static_cast<size_t>(width * height * 4), 0);

    std::lock_guard<std::mutex> lock(plugin_mutex());
    impl_->current_host() = impl_;
    if (!impl_->setup_x11())
        CASPAR_THROW_EXCEPTION(caspar_exception() << msg_info("Failed to initialize X11 for Flash"));
    if (!impl_->load_plugin())
        CASPAR_THROW_EXCEPTION(caspar_exception() << msg_info("Failed to load Adobe Flash NPAPI plugin"));
    if (!impl_->create_instance())
        CASPAR_THROW_EXCEPTION(caspar_exception() << msg_info("Failed to create Flash NPAPI instance"));
}

flash_npapi_host::~flash_npapi_host()
{
    if (!impl_)
        return;
    std::lock_guard<std::mutex> lock(plugin_mutex());
    impl_->current_host() = impl_;
    if (impl_->plugin_loaded_ && impl_->plugin_funcs().destroy) {
        NPSavedData* save = nullptr;
        impl_->plugin_funcs().destroy(&impl_->instance_, &save);
    }
    if (impl_->plugin_object_ && impl_->browser_funcs().releaseobject)
        impl_->browser_funcs().releaseobject(impl_->plugin_object_);
    if (impl_->window_object_ && impl_->browser_funcs().releaseobject)
        impl_->browser_funcs().releaseobject(impl_->window_object_);
    if (impl_->element_object_ && impl_->browser_funcs().releaseobject)
        impl_->browser_funcs().releaseobject(impl_->element_object_);
    if (impl_->plugin_loaded_) {
        auto& rt = runtime();
        if (rt.refs > 0)
            --rt.refs;
        // Keep the Adobe plugin loaded for the process lifetime. NP_Shutdown/reinit is unreliable.
        (void)rt;
    }
    if (impl_->display_) {
        if (impl_->gc_)
            XFreeGC(impl_->display_, impl_->gc_);
        if (impl_->pixmap_)
            XFreePixmap(impl_->display_, impl_->pixmap_);
        if (impl_->xwindow_)
            XDestroyWindow(impl_->display_, impl_->xwindow_);
        if (impl_->colormap_)
            XFreeColormap(impl_->display_, impl_->colormap_);
        XCloseDisplay(impl_->display_);
    }
    delete impl_;
    impl_ = nullptr;
}

void flash_npapi_host::set_print(const std::function<std::wstring()>& print) { impl_->print_ = print; }

bool flash_npapi_host::flash_call(const std::wstring& request, std::wstring& result)
{
    impl_->current_host()  = impl_;
    impl_->is_empty_       = false;
    impl_->call_successful_ = false;
    result.clear();

    for (int retries = 0; !impl_->call_successful_ && retries < 4; ++retries) {
        std::wstring call_result;
        if (!impl_->call_function_xml(request, call_result))
            impl_->call_parsed_invoke(request, call_result);
        if (!call_result.empty())
            result = call_result;
        impl_->pump_async();
        impl_->pump_timers();
        impl_->pump_x11();
    }
    return impl_->call_successful_;
}

void flash_npapi_host::tick()
{
    impl_->current_host() = impl_;
    impl_->pump_async();
    impl_->pump_timers();
    impl_->pump_x11();
    impl_->expose();
}

bool flash_npapi_host::draw(std::uint8_t* bgra, int width, int height)
{
    impl_->current_host() = impl_;
    const bool ok         = impl_->capture(bgra, width, height);
    impl_->invalid_rect_  = false;
    return ok;
}

bool flash_npapi_host::invalid_rect() const { return impl_->invalid_rect_; }
bool flash_npapi_host::is_empty() const { return impl_->is_empty_; }
bool flash_npapi_host::is_ready_to_render() const { return impl_->ready_to_render_; }

double flash_npapi_host::fps() const
{
    if (impl_->fps_interval_ > 0)
        return 1000.0 / static_cast<double>(impl_->fps_interval_);
    return 0.0;
}

std::wstring flash_npapi_host::print() const { return impl_->print(); }

}} // namespace caspar::flash
