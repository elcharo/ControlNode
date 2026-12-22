// Control Node - control para reproductores BluOS: cola, fuentes y ajustes de
// sonido, con cambio rapido de filtros Dirac Live. Win32 + GDI+ + WinHTTP, sin otras dependencias.
//
// Compilar (MSVC, "x64 Native Tools Command Prompt"):
//   rc app.rc
//   cl /std:c++17 /O2 /EHsc /utf-8 /DUNICODE /D_UNICODE main.cpp app.res /Fe:ControlNode.exe /link /MANIFEST:NO
// Compilar (Zig):
//   zig c++ -target x86_64-windows-gnu -std=c++17 -O2 -DUNICODE -D_UNICODE main.cpp app.rc
//     -o ControlNode.exe -lgdiplus -lwinhttp -lws2_32 -liphlpapi -lole32 -lgdi32 -luser32
//     -lshell32 -lshlwapi -lcomctl32 -ldwmapi -Wl,--subsystem,windows -municode
//
// Partes:  1) texto y XML   2) HTTP   3) modelo e hilos   4) busqueda en la red
//          5) dibujo        6) ventana
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <winhttp.h>
#include <iphlpapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
using std::max; using std::min;          // gdiplus.h los necesita sin NOMINMAX
#include <gdiplus.h>
#include "resource.h"
#ifdef _MSC_VER
#pragma comment(lib, "gdiplus")
#pragma comment(lib, "winhttp")
#pragma comment(lib, "ws2_32")
#pragma comment(lib, "iphlpapi")
#pragma comment(lib, "ole32")
#pragma comment(lib, "user32")
#pragma comment(lib, "gdi32")
#pragma comment(lib, "shell32")
#pragma comment(lib, "dwmapi")
#pragma comment(lib, "shlwapi")
#pragma comment(lib, "comctl32")
#endif
namespace gp = Gdiplus;
using std::string; using std::wstring; using std::vector;

// ---------------------------------------------------------------- 1) texto y XML

static wstring widen(const string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
static string narrow(const wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
static string unescapeXml(const string& s) {
    string o;
    for (size_t i = 0; i < s.size(); ++i) {
        size_t e;
        if (s[i] != '&' || (e = s.find(';', i)) == string::npos || e - i > 10) { o += s[i]; continue; }
        string n = s.substr(i + 1, e - i - 1);
        if (n == "amp") o += '&';
        else if (n == "lt") o += '<';
        else if (n == "gt") o += '>';
        else if (n == "quot") o += '"';
        else if (n == "apos") o += '\'';
        else if (n.size() > 1 && n[0] == '#') {
            unsigned long c = n[1] == 'x' ? strtoul(n.c_str() + 2, nullptr, 16) : strtoul(n.c_str() + 1, nullptr, 10);
            wstring w;
            if (c >= 0x10000 && c <= 0x10FFFF) { c -= 0x10000; w += (wchar_t)(0xD800 + (c >> 10)); w += (wchar_t)(0xDC00 + (c & 0x3FF)); }
            else if (c && c < 0x10000) w += (wchar_t)c;
            o += narrow(w);
        } else { o += s[i]; continue; }
        i = e;
    }
    return o;
}
// Un elemento: su etiqueta de apertura (para leer atributos) y su contenido.
struct Elem { string tag, body; size_t end = string::npos; bool ok() const { return end != string::npos; } };

static Elem findElem(const string& x, const string& name, size_t from = 0) {
    Elem r;
    for (size_t p = from; (p = x.find("<" + name, p)) != string::npos; ++p) {
        char c = p + 1 + name.size() < x.size() ? x[p + 1 + name.size()] : 0;
        if (!c || !strchr(" \t\r\n/>", c)) continue;
        size_t g = p; char q = 0;                       // fin de la etiqueta, salteando comillas
        for (; g < x.size(); ++g) {
            if (q) { if (x[g] == q) q = 0; }
            else if (x[g] == '"' || x[g] == '\'') q = x[g];
            else if (x[g] == '>') break;
        }
        if (g >= x.size()) return r;
        r.tag = x.substr(p, g - p + 1);
        if (x[g - 1] == '/') { r.end = g + 1; return r; }
        size_t e = x.find("</" + name + ">", g);
        if (e == string::npos) return r;
        r.body = x.substr(g + 1, e - g - 1);
        r.end = e + name.size() + 3;
        return r;
    }
    return r;
}
static string attr(const string& tag, const string& name) {
    for (size_t p = 0; (p = tag.find(name + "=", p)) != string::npos; ++p) {
        if (!p || !strchr(" \t\r\n", tag[p - 1])) continue;
        size_t q = p + name.size() + 1;
        if (q >= tag.size() || (tag[q] != '"' && tag[q] != '\'')) continue;
        size_t e = tag.find(tag[q], q + 1);
        return e == string::npos ? "" : unescapeXml(tag.substr(q + 1, e - q - 1));
    }
    return "";
}
static string text(const string& x, const string& name) { return unescapeXml(findElem(x, name).body); }
static int toInt(const string& s, int def) { return s.empty() ? def : atoi(s.c_str()); }

// ---------------------------------------------------------------- 2) HTTP

struct Addr { string host; int port = 11000;
    bool operator==(const Addr& o) const { return host == o.host && port == o.port; } };
struct Resp { int code = 0; string body; bool ok() const { return code >= 200 && code < 300; } };

static HINTERNET gLan, gWeb;   // gLan: directo al reproductor. gWeb: caratulas de internet.

static Resp request(HINTERNET ses, const string& host, int port, bool tls, const string& path,
                    const string* json, int recvMs) {
    Resp r;
    HINTERNET c = WinHttpConnect(ses, widen(host).c_str(), (INTERNET_PORT)port, 0);
    if (!c) return r;
    HINTERNET q = WinHttpOpenRequest(c, json ? L"POST" : L"GET", widen(path).c_str(), nullptr,
                                     WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, tls ? WINHTTP_FLAG_SECURE : 0);
    if (q) {
        WinHttpSetTimeouts(q, 4000, 3000, 5000, recvMs);
        // El equipo traduce los nombres de sus ajustes segun el idioma pedido: se usa el de Windows.
        static const wstring lang = [] { wchar_t n[LOCALE_NAME_MAX_LENGTH] = L"es"; GetUserDefaultLocaleName(n, LOCALE_NAME_MAX_LENGTH);
            wstring l = n; return L"Accept-Language: " + l + L"," + l.substr(0, l.find(L'-')) + L";q=0.9\r\n"; }();
        wstring hs = lang; if (json) hs += L"Content-Type: application/json\r\n"; const wchar_t* h = hs.c_str();
        DWORD n = json ? (DWORD)json->size() : 0;
        if (WinHttpSendRequest(q, h, (DWORD)-1L, json ? (void*)json->data() : nullptr, n, n, 0)
            && WinHttpReceiveResponse(q, nullptr)) {
            DWORD code = 0, sz = sizeof code;
            WinHttpQueryHeaders(q, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &sz, nullptr);
            char buf[16384]; DWORD got = 0; bool good = true;
            while ((good = WinHttpReadData(q, buf, sizeof buf, &got)) && got && r.body.size() < (16u << 20))
                r.body.append(buf, got);
            // Los ajustes contestan 205 sin cuerpo: ahi un error de lectura no importa.
            r.code = good || code == 205 || code == 204 ? (int)code : 0;
        }
        WinHttpCloseHandle(q);
    }
    WinHttpCloseHandle(c);
    return r;
}
static Resp get(const Addr& a, const string& path, int recvMs = 6000) {
    return request(gLan, a.host, a.port, false, path, nullptr, recvMs);
}
static bool splitUrl(const string& url, string& host, int& port, bool& tls, string& path) {
    size_t s = url.find("://");
    if (s == string::npos) return false;
    string scheme = url.substr(0, s);
    if (scheme != "http" && scheme != "https") return false;
    tls = scheme == "https";
    size_t b = s + 3, e = url.find_first_of("/?", b);
    string hp = url.substr(b, e == string::npos ? string::npos : e - b);
    path = e == string::npos ? "/" : url.substr(e);
    if (path[0] == '?') path = "/" + path;
    size_t c = hp.rfind(':');
    host = hp.substr(0, c);
    port = c == string::npos ? (tls ? 443 : 80) : atoi(hp.c_str() + c + 1);
    return !host.empty() && port > 0 && port < 65536;
}

// ---------------------------------------------------------------- 3) modelo e hilos

struct Opt { string id; wstring name; };
// Un ajuste tal como lo describe el propio equipo: la hoja Sonido se arma con esta lista.
struct Setting {
    string id, name, cls, value, path;      // cls: list, boolean, range, dual-range, button
    wstring title, units;
    vector<Opt> opts;
    double mn = 0, mx = 0, step = 1, gap = 0;   // gap: distancia minima entre las dos puntas
    vector<std::pair<string, string>> deps; // solo se puede usar si esos otros ajustes valen eso
    string off() const { return opts.size() == 2 ? opts[0].id : "OFF"; }
    string on() const { return opts.size() == 2 ? opts[1].id : "ON"; }
};
struct Song { int pos = 0; wstring title, artist, album; };
struct Source { wstring name; string path, key, image, input; };   // path: se reproduce; key: se recorre
struct Model {                       // solo lo toca el hilo de la ventana
    bool online = false, searching = false;
    wstring player, t1, t2, t3, msg, format;
    string state, service, streamUrl, image, backUrl, skipUrl, pid, sleep;
    int volume = 0, secs = 0, total = 0, song = -1, repeat = 2;
    bool mute = false, shuffle = false, canSeek = false;
    ULONGLONG secsAt = 0;
    bool setKnown = false;
    vector<Setting> set;
    string pendName, pendValue;      // cambio pedido y todavia no confirmado
    vector<Song> queue; int queueLen = -1; string queuePid; bool queueBusy = false;
    vector<Source> sources, inputs, presets; bool srcKnown = false;
    std::shared_ptr<gp::Bitmap> art;
    bool playing() const { return state == "play" || state == "stream"; }
    const Setting* find(const string& n) const { for (auto& s : set) if (s.name == n) return &s; return nullptr; }
} M;

static HWND gWnd;
static wstring gIni;                 // %APPDATA%\ControlNode\config.ini
static bool gFull = true;            // con hojas, o compacto como control remoto
static std::mutex gMx;               // protege gAddr
static Addr gAddr;
static std::atomic<int> gGen{0};     // cambia con cada reproductor: los hilos viejos se retiran
enum { WM_CALL = WM_APP + 1 };

// Ejecuta f en el hilo de la ventana, si todavia hablamos del mismo reproductor.
static void ui(int gen, std::function<void()> f) {
    auto* p = new std::function<void()>([gen, f] { if (gen == gGen) f(); });
    if (!PostMessageW(gWnd, WM_CALL, 0, (LPARAM)p)) delete p;
}
static Addr addr() { std::lock_guard<std::mutex> l(gMx); return gAddr; }
static void refresh() { InvalidateRect(gWnd, nullptr, FALSE); }
static void layout();

// Cola de trabajos de red: un solo hilo, en orden. Los de igual clave se reemplazan,
// asi arrastrar el volumen no acumula pedidos.
class Worker {
    std::mutex m; std::condition_variable cv;
    std::deque<std::pair<string, std::function<void()>>> q;
public:
    void start() { std::thread([this] {
        for (;;) {
            std::function<void()> f;
            { std::unique_lock<std::mutex> l(m); cv.wait(l, [this] { return !q.empty(); });
              f = std::move(q.front().second); q.pop_front(); }
            f();
        } }).detach(); }
    void add(const string& key, std::function<void()> f) {
        { std::lock_guard<std::mutex> l(m);
          if (!key.empty()) for (auto& j : q) if (j.first == key) { j.second = std::move(f); return; }
          q.emplace_back(key, std::move(f)); }
        cv.notify_one();
    }
} gCmd, gArt, gNav, gThumbs[3];


// Ajustes de audio. Dirac Live es uno mas ("eq-dirac"); no figuran en la API publica de BluOS.
//   leer    GET  /Settings?id=audio&schemaVersion=N    (el equipo redirige al puerto 11001)
//   cambiar POST <url del ajuste>   {"eq-dirac":"1"}   (siempre al puerto de control)
struct Menu { bool read = false; vector<Setting> set;
    const Setting* find(const string& n) const { for (auto& s : set) if (s.name == n) return &s; return nullptr; } };

static string pathOf(const string& u, const string& def) {      // del equipo solo se toma la ruta, nunca la direccion
    string h, path; int port; bool tls;
    if (!u.empty() && u[0] == '/') return u;
    return splitUrl(u, h, port, tls, path) ? path : def;
}
static Menu readMenu(const Addr& a) {
    Menu d;
    static std::mutex sm; static Addr sa; static string schema;  // el esquema se pide una vez por equipo
    string sv;
    { std::lock_guard<std::mutex> l(sm); if (sa == a) sv = schema; }
    if (sv.empty()) {
        Resp s = get(a, "/SyncStatus");
        if (!s.ok()) return d;
        sv = attr(findElem(s.body, "SyncStatus").tag, "schemaVersion");
        if (sv.empty() || sv.find_first_not_of("0123456789") != string::npos) sv = "34";
        std::lock_guard<std::mutex> l(sm); sa = a; schema = sv;
    }
    Resp r = get(a, "/Settings?id=audio&schemaVersion=" + sv);
    if (!r.ok() || !findElem(r.body, "settings").ok()) return d;
    d.read = true;
    string base = pathOf(attr(findElem(r.body, "menuGroup").tag, "url"), "/audiomodes");
    for (size_t p = 0;;) {
        Elem e = findElem(r.body, "setting", p);
        if (!e.ok()) break;
        p = e.end;
        Setting s; s.id = attr(e.tag, "id"); s.name = attr(e.tag, "name"); if (s.name.empty()) s.name = s.id;
        s.cls = attr(e.tag, "class"); s.value = attr(e.tag, "value"); s.title = widen(attr(e.tag, "displayName"));
        s.path = pathOf(attr(e.tag, "url"), base);
        for (size_t v = 0;;) {
            Elem o = findElem(e.body, "value", v);
            if (!o.ok()) break;
            v = o.end;
            string id = attr(o.tag, "name"), n = attr(o.tag, "displayName");
            if (!id.empty()) s.opts.push_back({id, widen(n.empty() ? id : n)});
            else if (!attr(o.tag, "min").empty()) {
                s.mn = atof(attr(o.tag, "min").c_str()); s.mx = atof(attr(o.tag, "max").c_str());
                s.gap = atof(attr(o.tag, "minRange").c_str()); s.step = atof(attr(o.tag, "step").c_str()); if (s.step <= 0) s.step = 1;
                s.units = widen(attr(o.tag, "units"));
            }
        }
        for (size_t v = 0;;) {
            Elem o = findElem(e.body, "dependsOn", v);
            if (!o.ok()) break;
            v = o.end; s.deps.push_back({attr(o.tag, "name"), attr(o.tag, "value")});
        }
        if (!s.name.empty()) d.set.push_back(s);
    }
    return d;
}
static void applyMenu(const Menu& d) {
    if (!d.read) return;
    M.setKnown = true; M.set = d.set; layout(); refresh();
}
static void pollMenu() {
    int gen = gGen; Addr a = addr();
    if (a.host.empty()) return;
    gCmd.add("menu", [=] { if (gen != gGen) return; Menu d = readMenu(a); ui(gen, [d] { applyMenu(d); }); });
}
template <class T> static const std::pair<string, string>* unmet(const T& m, const Setting& s) {
    for (auto& d : s.deps) { auto* o = m.find(d.first); if (o && o->value != d.second) return &d; }
    return nullptr;
}
static bool sameValue(const Setting& s, const string& a, const string& b) {
    auto eq = [](const char* x, const char* y) { return fabs(atof(x) - atof(y)) < 0.001; };
    if (s.cls == "range") return eq(a.c_str(), b.c_str());
    size_t i = a.find(','), j = b.find(',');
    if (s.cls == "dual-range" && i != string::npos && j != string::npos) return eq(a.c_str(), b.c_str()) && eq(a.c_str() + i + 1, b.c_str() + j + 1);
    return a == b;
}
static bool pair(const string& v, double& lo, double& hi) {
    size_t c = v.find(','); if (c == string::npos) return false;
    lo = atof(v.c_str()); hi = atof(v.c_str() + c + 1); return lo < hi;
}
static string jsonStr(const string& s) {
    string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o + "\"";
}
static void change(const string& name, const string& value) {
    auto* s = M.find(name);
    if (!M.online || !s || unmet(M, *s) || !M.pendName.empty() || sameValue(*s, s->value, value)) return;
    // Pasar a volumen fijo saca la senal al nivel maximo: se avisa antes, por el amplificador.
    if (name == "fixedVolume" && value == s->on() &&
        MessageBoxW(gWnd, L"Con volumen fijo el Node entrega la se\u00f1al al nivel m\u00e1ximo.\n\nBaj\u00e1 primero el volumen del amplificador. \u00bfContinuar?",
                    L"Control Node", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
    M.pendName = name; M.pendValue = value; M.msg.clear(); refresh();
    int gen = gGen; Addr a = addr();
    gCmd.add("", [=] {
        if (gen != gGen) return;
        Menu d = readMenu(a);                                 // pudo cambiar desde otra app
        auto* s = d.find(name); bool done = false;
        bool valid = s && !unmet(d, *s) && (s->cls != "list" || std::any_of(s->opts.begin(), s->opts.end(), [&](const Opt& o) { return o.id == value; }));
        if (valid) {
            string body = "{" + jsonStr(name) + ":" + (s->cls == "range" ? value : jsonStr(value)) + "}";
            Setting was = *s;
            Resp r = request(gLan, a.host, a.port, false, was.path, &body, 8000);
            // Se da por hecho solo cuando el propio equipo informa el valor nuevo.
            for (int i = 0; r.ok() && i < 6 && !done; ++i) {
                if (i) Sleep(400);
                Menu n = readMenu(a);
                if (n.read) { d = n; auto* t = d.find(name); done = t && sameValue(*t, t->value, value); }
            }
        }
        ui(gen, [=] {
            M.pendName.clear();
            if (!done) M.msg = L"El equipo no confirm\u00f3 el cambio";
            applyMenu(d); refresh();
        });
    });
}

// Cola de reproduccion, de a 200 temas.
static void loadQueue(int from) {
    int gen = gGen; Addr a = addr();
    gCmd.add("queue", [=] {
        if (gen != gGen) return;
        Resp r = get(a, "/Playlist?start=" + std::to_string(from) + "&end=" + std::to_string(from + 199), 15000);
        Elem pl = findElem(r.body, "playlist");
        bool ok = r.ok() && pl.ok(); vector<Song> v;
        for (size_t p = 0; ok;) {
            Elem e = findElem(pl.body, "song", p);
            if (!e.ok()) break;
            p = e.end; Song s; s.pos = toInt(attr(e.tag, "id"), from + (int)v.size());
            s.title = widen(text(e.body, "title")); s.artist = widen(text(e.body, "art")); s.album = widen(text(e.body, "alb"));
            if (s.title.empty()) s.title = widen(text(e.body, "fn"));
            v.push_back(s);
        }
        string id = attr(pl.tag, "id"); int len = toInt(attr(pl.tag, "length"), (int)v.size());
        ui(gen, [=] {
            M.queueBusy = false; if (!ok) { refresh(); return; }
            if (from == 0) M.queue = v;
            else if (id == M.queuePid && from == (int)M.queue.size()) M.queue.insert(M.queue.end(), v.begin(), v.end());
            else { loadQueue(0); return; }
            M.queuePid = id; M.queueLen = v.empty() ? (int)M.queue.size() : len; refresh();
        });
    });
}
static void sourcesChanged();
static void loadSources() {
    int gen = gGen; Addr a = addr();
    gCmd.add("sources", [=] {
        if (gen != gGen) return;
        Resp c = get(a, "/Browse", 15000), q = get(a, "/Presets");      // todas las fuentes, tal como las lista el equipo
        vector<Source> all, in, pr;
        for (size_t p = 0; c.ok();) {
            Elem e = findElem(c.body, "item", p); if (!e.ok()) break; p = e.end;
            Source s{widen(attr(e.tag, "text")), attr(e.tag, "playURL"), attr(e.tag, "browseKey"), attr(e.tag, "image"), attr(e.tag, "inputType")};
            if (!s.path.empty() && s.path[0] != '/') s.path.clear();
            if (s.name.empty() || (s.path.empty() && s.key.empty())) continue;
            all.push_back(s); if (s.key.empty()) in.push_back(s);
        }
        for (size_t p = 0; q.ok();) {
            Elem e = findElem(q.body, "preset", p); if (!e.ok()) break; p = e.end;
            string n = attr(e.tag, "name"), id = attr(e.tag, "id");
            if (!id.empty() && id.find_first_not_of("0123456789") == string::npos) pr.push_back({widen(n.empty() ? "Preset " + id : n), "/Preset?id=" + id, "", attr(e.tag, "image"), ""});
        }
        bool okC = c.ok(), okQ = q.ok();
        ui(gen, [=] { if (okC) { M.sources = all; M.inputs = in; } if (okQ) M.presets = pr; M.srcKnown = M.srcKnown || okC || okQ; if (okC) sourcesChanged(); refresh(); });
    });
}

static void send(const string& path, const string& key = "", std::function<void()> after = nullptr) {
    int gen = gGen; Addr a = addr();
    gCmd.add(key, [=] {
        if (gen != gGen) return;
        Resp r = get(a, path, 15000);
        bool ok = r.ok() && !findElem(r.body, "error").ok();
        ui(gen, [ok, after] { M.msg = ok ? L"" : L"El equipo no acept\u00f3 el comando"; if (after) after(); refresh(); });
    });
}

// Descarga y decodifica una imagen a un cuadrado de N pixeles. fill: recorta; si no, entra completa (iconos).
static std::shared_ptr<gp::Bitmap> fetchImage(const Addr& a, const string& image, int N, bool fill) {
    std::shared_ptr<gp::Bitmap> out;
    string h = a.host, path = image; int port = a.port; bool tls = false; HINTERNET s = gLan;
    if (image.empty()) return out;
    if (image[0] == '/') { if (image.compare(0, 8, "/Artwork") == 0) path += (image.find('?') == string::npos ? "?" : "&") + string("followRedirects=1"); }
    else { if (!splitUrl(image, h, port, tls, path)) return out; if (h != a.host) s = gWeb; }
    Resp r = request(s, h, port, tls, path, nullptr, 10000);
    if (!r.ok() || r.body.empty()) return out;
    IStream* st = SHCreateMemStream((const BYTE*)r.body.data(), (UINT)r.body.size());
    if (!st) return out;
    { gp::Bitmap b(st);
      if (b.GetLastStatus() == gp::Ok && b.GetWidth() && b.GetHeight()) {
          out = std::make_shared<gp::Bitmap>(N, N, PixelFormat32bppPARGB);
          gp::Graphics g(out.get());
          g.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic); g.SetPixelOffsetMode(gp::PixelOffsetModeHalf);
          float kx = (float)N / b.GetWidth(), ky = (float)N / b.GetHeight(), k = fill ? max(kx, ky) : min(kx, ky), w = b.GetWidth() * k, hh = b.GetHeight() * k;
          g.DrawImage(&b, gp::RectF((N - w) / 2, (N - hh) / 2, w, hh));
      } }
    st->Release();
    return out;
}
static void loadArt(const string& image, int gen) {
    Addr a = addr();
    gArt.add("art", [=] { if (gen != gGen) return; auto b = fetchImage(a, image, 480, true); ui(gen, [=] { if (M.image == image) { M.art = b; refresh(); } }); });
}
// Miniaturas: se piden al dibujarlas y se descartan las que hace rato no se ven.
struct Thumb { std::shared_ptr<gp::Bitmap> bmp; bool busy = false, done = false; std::shared_ptr<std::atomic<ULONGLONG>> seen = std::make_shared<std::atomic<ULONGLONG>>(0); };
static std::map<string, Thumb> gThumb;
static gp::Bitmap* thumb(const string& url, bool fill) {
    if (url.empty()) return nullptr;
    auto& t = gThumb[url]; *t.seen = GetTickCount64();
    if (!t.done && !t.busy) {
        t.busy = true; int gen = gGen; Addr a = addr(); auto seen = t.seen;
        gThumbs[std::hash<string>()(url) % 3].add("", [=] {
            if (gen != gGen) return;
            bool skip = GetTickCount64() - *seen > 1500;              // ya se desplazo fuera de la vista
            auto b = skip ? nullptr : fetchImage(a, url, 200, fill);
            ui(gen, [=] { auto i = gThumb.find(url); if (i == gThumb.end()) return; i->second.busy = false; i->second.done = !skip; i->second.bmp = b; refresh(); });
        });
        if (gThumb.size() > 250) {
            ULONGLONG old = GetTickCount64() - 5000;
            for (auto i = gThumb.begin(); i != gThumb.end();) if (!i->second.busy && *i->second.seen < old) i = gThumb.erase(i); else ++i;
        }
    }
    auto i = gThumb.find(url); return i == gThumb.end() ? nullptr : i->second.bmp.get();
}

// Hoja Musica: un explorador generico. Cada servicio (Tidal, YouTube Music, radios...) contesta con la
// misma estructura, asi que la pagina se arma con lo que cada uno mande.
struct Item { string type, key, play, autoplay, menu, image; wstring t1, t2; };    // type "heading" = titulo de seccion
struct Page { string key, q, next, search, play; wstring title, error; vector<Item> items; bool busy = false, loaded = false; float scroll = 0;
              int source = -1; };                                    // source: entrada que solo se activa
static vector<std::shared_ptr<Page>> gPages;                         // el camino recorrido; la ultima es la que se ve
static int gSrc = -1;                                                // fuente elegida a la izquierda; -2 = presets
static string gSrcId;                                                // la misma, por identificador: el orden de la lista puede cambiar
struct Place { vector<std::shared_ptr<Page>> pages; float scroll = 0; };
static std::map<string, Place> gPlaces;                              // donde quedo cada fuente
static string sourceId(int i) { return i == -2 ? "presets" : i >= 0 && i < (int)M.sources.size() ? (M.sources[i].key.empty() ? M.sources[i].path : M.sources[i].key) : ""; }
static void sourcesChanged();
static string urlEncode(const string& s) {
    string o; char b[4];
    for (unsigned char c : s) if (c < 128 && (isalnum(c) || strchr("-_.~", c))) o += (char)c; else { snprintf(b, sizeof b, "%%%02X", c); o += b; }
    return o;
}
static void parseItems(const string& x, Page& p) {
    for (size_t i = 0; (i = x.find('<', i)) != string::npos;) {
        size_t g = i; char q = 0;
        for (; g < x.size(); ++g) { if (q) { if (x[g] == q) q = 0; } else if (x[g] == '"' || x[g] == '\'') q = x[g]; else if (x[g] == '>') break; }
        if (g >= x.size()) break;
        string tag = x.substr(i, g - i + 1); i = g + 1;
        auto is = [&](const char* n) { size_t l = strlen(n); return tag.compare(1, l, n) == 0 && strchr(" \t\r\n/>", tag[l + 1]); };
        if (is("category")) { Item h; h.type = "heading"; h.t1 = widen(attr(tag, "text")); h.key = attr(tag, "nextKey"); if (!h.t1.empty()) p.items.push_back(h); }
        else if (is("item")) {
            Item t; t.type = attr(tag, "type"); t.key = attr(tag, "browseKey"); t.play = attr(tag, "playURL"); t.autoplay = attr(tag, "autoplayURL");
            t.menu = attr(tag, "contextMenuKey"); t.image = attr(tag, "image"); t.t1 = widen(attr(tag, "text")); t.t2 = widen(attr(tag, "text2"));
            if (!t.play.empty() && t.play[0] != '/') t.play.clear();
            if (!t.autoplay.empty() && t.autoplay[0] != '/') t.autoplay.clear();
            if (!t.t1.empty()) p.items.push_back(t);
        }
    }
}
static void loadPage(std::shared_ptr<Page> pg, bool more) {
    if (pg->busy || (more && pg->next.empty())) return;
    pg->busy = true; refresh(); int gen = gGen; Addr a = addr();
    string path = "/Browse?key=" + urlEncode(more ? pg->next : pg->key) + (!more && !pg->q.empty() ? "&q=" + urlEncode(pg->q) : "");
    gNav.add("", [=] {
        if (gen != gGen) return;
        Resp r = get(a, path, 25000); auto n = std::make_shared<Page>(); Elem b = findElem(r.body, "browse"); bool ok = r.ok() && b.ok();
        if (ok) { n->next = attr(b.tag, "nextKey"); n->search = attr(b.tag, "searchKey"); n->play = attr(b.tag, "playURL"); parseItems(b.body, *n); }
        else { Elem e = findElem(r.body, "error"); n->error = widen(text(e.body, "message")); if (n->error.empty()) n->error = L"El servicio no respondi\u00f3"; }
        ui(gen, [=] {
            pg->busy = false; pg->loaded = true;
            if (!ok) { pg->error = n->error; pg->next.clear(); refresh(); return; }
            pg->error.clear(); pg->next = n->next == pg->next ? "" : n->next;
            if (!more) { pg->search = n->search; pg->play = !n->play.empty() && n->play[0] == '/' ? n->play : ""; pg->items.clear(); }
            pg->items.insert(pg->items.end(), n->items.begin(), n->items.end()); refresh();
        });
    });
}

static int gDrag = 0;                // 1 = volumen, 2 = un ajuste de la hoja Sonido
static int gVolShown = -1; static ULONGLONG gVolHold = 0;   // volumen recien pedido


static void applyStatus(const string& x, int gen) {
    M.online = true; M.searching = false;
    M.state = text(x, "state"); M.service = text(x, "service");
    M.t1 = widen(text(x, "title1")); M.t2 = widen(text(x, "title2")); M.t3 = widen(text(x, "title3"));
    if (M.t1.empty()) M.t1 = widen(text(x, "name"));
    M.volume = toInt(text(x, "volume"), 0); M.mute = text(x, "mute") == "1";
    M.secs = toInt(text(x, "secs"), 0); M.total = toInt(text(x, "totlen"), 0); M.secsAt = GetTickCount64();
    M.canSeek = M.total > 0 && text(x, "canSeek") != "0"; M.shuffle = text(x, "shuffle") == "1"; M.repeat = toInt(text(x, "repeat"), 2); M.sleep = text(x, "sleep");
    M.song = toInt(text(x, "song"), -1); M.pid = text(x, "pid"); M.format = widen(text(x, "streamFormat"));
    M.streamUrl = text(x, "streamUrl"); M.backUrl.clear(); M.skipUrl.clear();
    string acts = findElem(x, "actions").body;                 // las radios traen sus propios comandos
    for (size_t p = 0;;) {
        Elem e = findElem(acts, "action", p);
        if (!e.ok()) break;
        p = e.end;
        string n = attr(e.tag, "name"), u = attr(e.tag, "url");
        if (u.empty() || u[0] != '/') continue;
        if (n == "back") M.backUrl = u; else if (n == "skip") M.skipUrl = u;
    }
    if (gDrag != 1 && GetTickCount64() > gVolHold) gVolShown = -1;
    string img = text(x, "image");
    if (img != M.image) { M.image = img; M.art.reset(); loadArt(img, gen); }
    if (gFull && (M.queueLen < 0 || M.pid != M.queuePid)) loadQueue(0);
    refresh();
}

// Un hilo por reproductor: /Status con espera larga (contesta apenas algo cambia).
static void statusLoop(Addr a, int gen) {
    string etag; bool first = true;
    while (gen == gGen) {
        if (first) {
            Resp s = get(a, "/SyncStatus");
            wstring n = widen(attr(findElem(s.body, "SyncStatus").tag, "name"));
            if (s.ok() && !n.empty()) ui(gen, [n] { M.player = n; refresh(); });
        }
        ULONGLONG t0 = GetTickCount64();
        Resp r = get(a, etag.empty() ? "/Status" : "/Status?timeout=50&etag=" + etag, etag.empty() ? 6000 : 65000);
        if (gen != gGen) return;
        Elem st = findElem(r.body, "status");
        if (r.ok() && st.ok()) {
            etag = attr(st.tag, "etag");
            string x = r.body; bool f = first; first = false;
            ui(gen, [x, gen, f] { applyStatus(x, gen); if (f) { pollMenu(); loadSources(); } });
            // La API pide al menos 1 s entre consultas seguidas (30 s si el equipo no da etag).
            ULONGLONG gap = etag.empty() ? 30000 : 1000, used = GetTickCount64() - t0;
            if (used < gap) Sleep((DWORD)(gap - used));
        } else {
            etag.clear(); first = true;
            ui(gen, [] { M.online = false; M.pendName.clear(); M.queueBusy = false; refresh(); });
            Sleep(3000);
        }
    }
}


// ---------------------------------------------------------------- 4) busqueda en la red

struct Found { Addr a; wstring name; };

// Prueba el puerto 11000 en la subred /24 de cada placa de red privada. Se usa esto y no el
// anuncio por UDP de BluOS para no necesitar un permiso de entrada en el firewall de Windows.
static vector<Found> scan() {
    vector<Found> out; vector<unsigned> nets;
    ULONG sz = 32768; vector<BYTE> buf(sz);
    auto* aa = (IP_ADAPTER_ADDRESSES*)buf.data();
    ULONG fl = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG e = GetAdaptersAddresses(AF_INET, fl, nullptr, aa, &sz);
    if (e == ERROR_BUFFER_OVERFLOW) { buf.resize(sz); aa = (IP_ADAPTER_ADDRESSES*)buf.data(); e = GetAdaptersAddresses(AF_INET, fl, nullptr, aa, &sz); }
    if (e != NO_ERROR) return out;
    for (auto* p = aa; p; p = p->Next) {
        if (p->OperStatus != IfOperStatusUp || p->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* u = p->FirstUnicastAddress; u; u = u->Next) {
            unsigned ip = ntohl(((sockaddr_in*)u->Address.lpSockaddr)->sin_addr.s_addr);
            bool priv = (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8;
            if (priv && std::find(nets.begin(), nets.end(), ip & ~255u) == nets.end()) nets.push_back(ip & ~255u);
        }
    }
    for (unsigned net : nets) for (unsigned base = 1; base < 255; base += 60) {   // tandas de 60 (tope de FD_SET: 64)
        vector<std::pair<SOCKET, unsigned>> ss;
        for (unsigned i = base; i < min(base + 60, 255u); ++i) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
            if (s == INVALID_SOCKET) continue;
            u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
            sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(11000); to.sin_addr.s_addr = htonl(net + i);
            connect(s, (sockaddr*)&to, sizeof to);
            ss.push_back({s, net + i});
        }
        ULONGLONG until = GetTickCount64() + 700;
        while (!ss.empty()) {
            ULONGLONG now = GetTickCount64();
            if (now >= until) break;
            fd_set w, x; FD_ZERO(&w); FD_ZERO(&x);
            for (auto& s : ss) { FD_SET(s.first, &w); FD_SET(s.first, &x); }
            timeval tv{0, (long)(until - now) * 1000};
            if (select(0, nullptr, &w, &x, &tv) <= 0) break;
            for (size_t i = ss.size(); i-- > 0;) {
                bool ok = FD_ISSET(ss[i].first, &w), bad = FD_ISSET(ss[i].first, &x);
                if (!ok && !bad) continue;
                closesocket(ss[i].first);
                if (ok) { in_addr n; n.s_addr = htonl(ss[i].second); char t[32]; inet_ntop(AF_INET, &n, t, sizeof t); out.push_back({{t, 11000}, L""}); }
                ss.erase(ss.begin() + i);
            }
        }
        for (auto& s : ss) closesocket(s.first);
    }
    vector<Found> good;                                        // solo los que contestan como BluOS
    for (auto& f : out) {
        Resp r = get(f.a, "/SyncStatus", 3000);
        Elem s = findElem(r.body, "SyncStatus");
        if (!r.ok() || !s.ok()) continue;
        f.name = widen(attr(s.tag, "name")); if (f.name.empty()) f.name = widen(f.a.host);
        good.push_back(f);
    }
    return good;
}

// Configuracion: %APPDATA%\ControlNode\config.ini
static bool gTop = false;
static void saveCfg(const wchar_t* k, const wstring& v) { WritePrivateProfileStringW(L"app", k, v.c_str(), gIni.c_str()); }
static wstring loadCfg(const wchar_t* k) { wchar_t b[300]; GetPrivateProfileStringW(L"app", k, L"", b, 300, gIni.c_str()); return b; }

static bool parseAddr(string s, Addr& a) {
    s.erase(0, s.find_first_not_of(" \t")); s.erase(s.find_last_not_of(" \t") + 1);
    size_t c = s.find(':');
    a.host = s.substr(0, c); a.port = c == string::npos ? 11000 : atoi(s.c_str() + c + 1);
    return !a.host.empty() && a.port > 0 && a.port < 65536 &&
        std::all_of(a.host.begin(), a.host.end(), [](unsigned char ch) { return (ch < 128 && isalnum(ch)) || ch == '.' || ch == '-'; });
}
static void resetScroll();
static void connectTo(const Addr& a) {
    int gen = ++gGen;
    { std::lock_guard<std::mutex> l(gMx); gAddr = a; }
    M = Model(); M.player = widen(a.host); resetScroll(); gDrag = 0; gVolShown = -1;
    saveCfg(L"equipo", widen(a.host + ":" + std::to_string(a.port)));
    layout(); refresh();
    std::thread(statusLoop, a, gen).detach();
}
static vector<Found> gFound;
static void chooseMenu(bool afterScan);
static void search(bool showMenu) {
    if (M.searching) return;
    M.searching = true; M.msg.clear(); refresh();
    int gen = gGen;
    std::thread([=] {
        auto f = scan();
        ui(gen, [=] {
            M.searching = false; gFound = f; refresh();
            if (f.empty()) { if (!M.online) M.msg = L"No encontr\u00e9 ning\u00fan equipo BluOS en la red"; }
            else if (f.size() == 1 && !M.online) connectTo(f[0].a);
            else if (showMenu || !M.online) chooseMenu(true);
        });
    }).detach();
}

// ---------------------------------------------------------------- 5) dibujo

// Cada elemento que se dibuja registra su zona de clic: lo que se ve es lo que se puede tocar.
enum Id { NONE, PLAYER, PIN, MODE, TAB, BACK, PLAY, SKIP, MUTE, VDOWN, VUP, VSLIDER, DIRAC, DIRACMENU, SHUFFLE, REPEAT, SLEEP,
          QROW, QDEL, SRC, MITEM, MPLAY, MMENU, MBACK, MCRUMB, MALL, INPLAY, SEEK, RLIMITS, OPT, TOGGLE, RDOWN, RUP, RSLIDER };
enum { T_NOW, T_MUSIC, T_SOUND, TABS };
struct Hit { int id = NONE, arg = 0; gp::RectF r; bool en = true; };
static vector<Hit> gHits; static Hit gHot, gDown; static gp::RectF gClip;
static float gScale = 1, W = 760, H = 620;
static int gTab = T_NOW; static float gScroll[TABS] = {}, gTall[TABS] = {}; static bool gFollow = true;
static double gLimLo = 0, gLimHi = 0;                            // limites de volumen mientras se arrastran
static int gSeekTo = 0;                                          // segundo elegido mientras se arrastra el avance
static double gRangeShown = 0; static gp::RectF gTrack;           // perilla que se arrastra
static const float TOP = 56, BAR = 92;

static HWND gFind; static HFONT gFindFont; static HBRUSH gFindBg;   // campo de busqueda (control EDIT de Windows)
static void resetScroll() { gPages.clear(); gPlaces.clear(); gSrc = -1; gSrcId.clear(); gThumb.clear(); for (auto& s : gScroll) s = 0; gFollow = true; }
static const Setting* dirac() { return M.find("eq-dirac"); }
static void layout() {
    if (gFull) { W = 760; H = 620; }
    else { auto* d = dirac(); int n = d ? (int)d->opts.size() : 0; W = 340; H = 516 + max(1, (n + 1) / 2) * 44.f + 28; }
    if (!gWnd) return;
    RECT rc{0, 0, (LONG)lround(W * gScale), (LONG)lround(H * gScale)}, w; GetClientRect(gWnd, &w);
    if (w.right == rc.right && w.bottom == rc.bottom) return;
    AdjustWindowRectExForDpi(&rc, (DWORD)GetWindowLongPtrW(gWnd, GWL_STYLE), FALSE, 0, (UINT)lround(gScale * 96));
    int cw = rc.right - rc.left, ch = rc.bottom - rc.top; GetWindowRect(gWnd, &w);
    MONITORINFO mi{sizeof mi}; GetMonitorInfoW(MonitorFromWindow(gWnd, MONITOR_DEFAULTTONEAREST), &mi);
    LONG x = max(mi.rcWork.left, min(w.left, mi.rcWork.right - cw)), y = max(mi.rcWork.top, min(w.top, mi.rcWork.bottom - ch));
    SetWindowPos(gWnd, nullptr, x, y, cw, ch, SWP_NOZORDER | SWP_NOACTIVATE);
}
static int shownVol() { return gVolShown >= 0 ? gVolShown : max(0, M.volume); }

static const gp::Color BG(255, 22, 24, 28), CARD(255, 36, 39, 45), HOVER(255, 50, 54, 62), INK(255, 238, 239, 242), DIM(255, 160, 165, 175),
                       OFF(255, 112, 117, 128), ACC(255, 233, 168, 76), ACCINK(255, 34, 24, 8), BAD(255, 240, 140, 120), BARBG(255, 29, 31, 36);

static bool hit(int id, int arg, gp::RectF r, bool en = true) {     // registra la zona; dice si el cursor esta encima
    gp::RectF c; if (!gp::RectF::Intersect(c, r, gClip) || c.IsEmptyArea()) return false;
    gHits.push_back({id, arg, c, en}); return en && gHot.id == id && gHot.arg == arg;
}
static void rounded(gp::GraphicsPath& p, gp::RectF r, float d) {
    p.AddArc(r.X, r.Y, d, d, 180, 90); p.AddArc(r.GetRight() - d, r.Y, d, d, 270, 90);
    p.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0, 90); p.AddArc(r.X, r.GetBottom() - d, d, d, 90, 90); p.CloseFigure();
}
static void box(gp::Graphics& g, gp::RectF r, float radius, gp::Color c) { gp::GraphicsPath p; rounded(p, r, radius * 2); gp::SolidBrush b(c); g.FillPath(&b, &p); }
static const auto LEFT = gp::StringAlignmentNear, MID = gp::StringAlignmentCenter, RIGHT = gp::StringAlignmentFar;
static void label(gp::Graphics& g, const wstring& s, gp::RectF r, float px, gp::Color c, bool bold = false, gp::StringAlignment al = MID) {
    static gp::FontFamily seg(L"Segoe UI"); static bool has = seg.IsAvailable();
    gp::Font f(has ? &seg : gp::FontFamily::GenericSansSerif(), px, bold ? gp::FontStyleBold : gp::FontStyleRegular, gp::UnitPixel);
    gp::StringFormat sf(gp::StringFormatFlagsNoWrap); sf.SetAlignment(al); sf.SetLineAlignment(MID); sf.SetTrimming(gp::StringTrimmingEllipsisCharacter);
    gp::SolidBrush b(c); g.DrawString(s.c_str(), -1, &f, r, &sf, &b);
}
static void tri(gp::Graphics& g, float x, float y, float w, float h, gp::Color c) {   // w negativo apunta a la izquierda
    gp::PointF p[3] = {{x, y - h / 2}, {x + w, y}, {x, y + h / 2}}; gp::SolidBrush b(c); g.FillPolygon(&b, p, 3);
}
static void chevron(gp::Graphics& g, float x, float y, gp::Color c) { gp::Pen v(c, 1.8f); g.DrawLine(&v, x - 4, y - 2, x, y + 2); g.DrawLine(&v, x, y + 2, x + 4, y - 2); }
static wstring clock(int s) { wchar_t b[32]; swprintf(b, 32, L"%d:%02d", s / 60, s % 60); return b; }
static wstring num(double v, const wstring& u, bool sign) {
    wchar_t b[40]; swprintf(b, 40, sign && v > 0 ? L"+%g" : L"%g", v); wstring s = b; for (auto& c : s) if (c == L'.') c = L',';
    return u.empty() ? s : s + L" " + u;
}
static float fitSize(gp::Graphics& g, const wstring& s, float w, float px, bool bold) {   // achica la letra si no entra
    for (; px > 10.5f; px -= 0.5f) {
        gp::FontFamily f(L"Segoe UI"); gp::Font t(f.IsAvailable() ? &f : gp::FontFamily::GenericSansSerif(), px, bold ? gp::FontStyleBold : gp::FontStyleRegular, gp::UnitPixel);
        gp::RectF b; g.MeasureString(s.c_str(), -1, &t, gp::PointF(0, 0), &b); if (b.Width <= w) break;
    }
    return px;
}
// Boton de texto. on = elegido, pend = pedido y sin confirmar.
static void chip(gp::Graphics& g, int id, int arg, gp::RectF r, const wstring& s, bool on, bool pend = false, bool en = true) {
    bool h = hit(id, arg, r, en);
    box(g, r, 8, on && en ? ACC : on ? HOVER : h ? HOVER : CARD);
    if (pend) { gp::GraphicsPath p; gp::RectF q = r; q.Inflate(-1, -1); rounded(p, q, 14); gp::Pen o(ACC, 2); g.DrawPath(&o, &p); }
    label(g, s, {r.X + 6, r.Y, r.Width - 12, r.Height}, fitSize(g, s, r.Width - 12, 13.5f, on), !en ? OFF : on ? ACCINK : INK, on);
}
static void slider(gp::Graphics& g, int id, int arg, gp::RectF r, float t, bool en, bool grey, bool drag) {
    bool h = hit(id, arg, r, en); float cy = r.Y + r.Height / 2, x0 = r.X + 7, w = r.Width - 14, x = x0 + w * t;
    box(g, {x0, cy - 2, w, 4}, 2, HOVER); if (!en) return;
    if (x - x0 > 4) box(g, {x0, cy - 2, x - x0, 4}, 2, grey ? OFF : ACC);
    float q = h || drag ? 8.f : 7.f; gp::SolidBrush kb(INK); g.FillEllipse(&kb, x - q, cy - q, 2 * q, 2 * q);
}
static void plusMinus(gp::Graphics& g, int id, int arg, gp::RectF r, bool plus, bool en) {
    if (hit(id, arg, r, en)) box(g, r, 8, HOVER);
    float cx = r.X + r.Width / 2, cy = r.Y + r.Height / 2; gp::Pen p(en ? INK : OFF, 2);
    g.DrawLine(&p, cx - 6, cy, cx + 6, cy); if (plus) g.DrawLine(&p, cx, cy - 6, cx, cy + 6);
}
static void cover(gp::Graphics& g, gp::RectF r, float radius) {
    gp::GraphicsPath p; rounded(p, r, radius * 2);
    if (M.art) { gp::TextureBrush tb(M.art.get()); float k = r.Width / M.art->GetWidth(); tb.TranslateTransform(r.X, r.Y); tb.ScaleTransform(k, k); g.FillPath(&tb, &p); return; }
    gp::SolidBrush b(CARD); g.FillPath(&b, &p); float cx = r.X + r.Width / 2, cy = r.Y + r.Height / 2, a = r.Width * .17f, c = r.Width * .04f;
    gp::Pen o(OFF, max(1.5f, r.Width * .015f)); g.DrawEllipse(&o, cx - a, cy - a, 2 * a, 2 * a); g.DrawEllipse(&o, cx - c, cy - c, 2 * c, 2 * c);
}
static void titles(wstring& a, wstring& b, wstring& c) {
    a = M.t1; b = M.t2; c = M.t3;
    if (!M.online) { a = M.searching ? L"Buscando equipos\u2026" : L"Sin conexi\u00f3n"; b = M.searching ? L"" : L"Toc\u00e1 el nombre de arriba para elegir equipo"; c = L""; }
    else if (a.empty()) a = L"Nada en reproducci\u00f3n";
}
static int elapsed() {                                               // segundo actual, o el que se esta eligiendo
    if (gDrag == 4) return gSeekTo;
    return min(M.total, M.secs + (M.playing() ? (int)((GetTickCount64() - M.secsAt) / 1000) : 0));
}
static void seekBar(gp::Graphics& g, int arg, float x, float y, float w, bool knob) {
    bool h = hit(SEEK, arg, {x, y - 8, w, 19}, M.canSeek), dr = gDrag == 4; float k = w * elapsed() / M.total;
    float t = h || dr ? 5.f : 3.f; box(g, {x, y + 1.5f - t / 2, w, t}, t / 2, HOVER); if (k > t) box(g, {x, y + 1.5f - t / 2, k, t}, t / 2, ACC);
    if ((knob || h || dr) && M.canSeek) { float q = h || dr ? 7.f : 5.f, c = max(q, min(w - q, k)); gp::SolidBrush b(INK); g.FillEllipse(&b, x + c - q, y + 1.5f - q, 2 * q, 2 * q); }
}
static void progress(gp::Graphics& g, float x, float y, float w) {
    if (!M.online || M.total <= 0) return;
    seekBar(g, 0, x + 44, y, w - 88, true);
    label(g, clock(elapsed()), {x - 6, y - 8, 46, 18}, 11, gDrag == 4 ? ACC : DIM, gDrag == 4); label(g, clock(M.total), {x + w - 40, y - 8, 46, 18}, 11, DIM);
}
static void playerButton(gp::Graphics& g, gp::RectF r) {
    if (hit(PLAYER, 0, r)) box(g, r, 8, HOVER);
    float cy = r.Y + r.Height / 2; gp::SolidBrush d(M.online ? gp::Color(255, 110, 200, 130) : BAD); g.FillEllipse(&d, r.X + 8, cy - 4, 8.f, 8.f);
    // Nombre y, al lado, la fuente en uso; si suena la lista, la IP.
    wstring n = M.player.empty() ? L"Elegir equipo" : M.player, d2 = M.searching ? L"Buscando\u2026" : L""; bool ext = false;
    if (d2.empty() && M.online && M.service == "Capture") for (auto& i : M.inputs) if (i.name == M.t1) { d2 = i.name; ext = true; }
    if (d2.empty() && !M.player.empty()) { d2 = widen(addr().host); if (d2 == n) d2.clear(); }
    float room = r.Width - 48; gp::FontFamily ff(L"Segoe UI"); gp::Font f(ff.IsAvailable() ? &ff : gp::FontFamily::GenericSansSerif(), 14, gp::FontStyleBold, gp::UnitPixel);
    gp::RectF b; g.MeasureString(n.c_str(), -1, &f, gp::PointF(0, 0), &b); float nw = min(b.Width + 4, d2.empty() ? room : room * .6f);
    label(g, n, {r.X + 22, r.Y, nw, r.Height}, 14, INK, true, LEFT);
    if (!d2.empty()) label(g, d2, {r.X + 24 + nw, r.Y, room - nw - 2, r.Height}, 12.5f, ext ? ACC : DIM, false, LEFT);
    chevron(g, r.GetRight() - 14, cy, DIM);
}
static void corner(gp::Graphics& g) {                                // compacto / hojas, y siempre visible
    gp::RectF m(W - 80, 12, 32, 32), p(W - 44, 12, 32, 32);
    if (hit(MODE, 0, m)) box(g, m, 8, HOVER);
    gp::Pen o(DIM, 1.8f); float x = m.X + 16, y = m.Y + 16;
    if (gFull) g.DrawRectangle(&o, x - 5, y - 8, 10.f, 16.f); else { g.DrawRectangle(&o, x - 9, y - 7, 18.f, 14.f); g.DrawLine(&o, x - 9, y - 3, x + 9, y - 3); }
    if (hit(PIN, 0, p)) box(g, p, 8, HOVER);
    gp::Color pc = gTop ? ACC : DIM; gp::SolidBrush b(pc); gp::Pen q(pc, 2); x = p.X + 16; y = p.Y + 16;
    g.FillRectangle(&b, x - 4, y - 9, 8.f, 9.f); g.DrawLine(&q, x - 7, y + 1, x + 7, y + 1); g.DrawLine(&q, x, y + 1, x, y + 9);
}
static void transport(gp::Graphics& g, float cx, float cy, float big, float gap) {
    bool radio = !M.streamUrl.empty(), eb = M.online && (!radio || !M.backUrl.empty()), es = M.online && (!radio || !M.skipUrl.empty());
    gp::RectF b(cx - gap - 22, cy - 22, 44, 44), s(cx + gap - 22, cy - 22, 44, 44), p(cx - big / 2, cy - big / 2, big, big);
    if (hit(BACK, 0, b, eb)) box(g, b, 8, HOVER);
    if (hit(SKIP, 0, s, es)) box(g, s, 8, HOVER);
    gp::Color cb = eb ? INK : OFF, cs = es ? INK : OFF; gp::SolidBrush bb(cb), bs(cs); float x = cx - gap;
    g.FillRectangle(&bb, x - 10, cy - 9, 3.f, 18.f); tri(g, x + 9, cy, -16, 18, cb); x = cx + gap;
    g.FillRectangle(&bs, x + 7, cy - 9, 3.f, 18.f); tri(g, x - 9, cy, 16, 18, cs);
    bool h = hit(PLAY, 0, p, M.online); gp::SolidBrush d(!M.online ? CARD : h ? gp::Color(255, 245, 188, 104) : ACC); g.FillEllipse(&d, p);
    gp::Color pi = M.online ? ACCINK : OFF; gp::SolidBrush pb(pi); float k = big / 60;
    if (M.playing()) { g.FillRectangle(&pb, cx - 9 * k, cy - 11 * k, 6 * k, 22 * k); g.FillRectangle(&pb, cx + 3 * k, cy - 11 * k, 6 * k, 22 * k); } else tri(g, cx - 7 * k, cy, 20 * k, 24 * k, pi);
}
static void volume(gp::Graphics& g, float x, float y, float w) {
    bool en = M.online && M.volume >= 0; gp::RectF m(x, y, 32, 32);    // -1 = volumen fijo
    if (hit(MUTE, 0, m, en)) box(g, m, 8, HOVER);
    float cx = x + 16, cy = y + 16; gp::Color mc = !en ? OFF : M.mute ? BAD : INK; gp::SolidBrush mb(mc); gp::Pen mp(mc, 2);
    gp::PointF p[6] = {{cx - 10, cy - 4}, {cx - 6, cy - 4}, {cx, cy - 9}, {cx, cy + 9}, {cx - 6, cy + 4}, {cx - 10, cy + 4}}; g.FillPolygon(&mb, p, 6);
    if (M.mute) { g.DrawLine(&mp, cx + 4, cy - 4, cx + 11, cy + 4); g.DrawLine(&mp, cx + 11, cy - 4, cx + 4, cy + 4); }
    else { g.DrawArc(&mp, cx - 2, cy - 5, 8.f, 10.f, -60.f, 120.f); g.DrawArc(&mp, cx - 3, cy - 9, 14.f, 18.f, -60.f, 120.f); }
    plusMinus(g, VDOWN, 0, {x + 34, y, 30, 32}, false, en); plusMinus(g, VUP, 0, {x + w - 68, y, 30, 32}, true, en);
    slider(g, VSLIDER, 0, {x + 66, y, w - 136, 32}, shownVol() / 100.f, en, M.mute, gDrag == 1);
    if (M.online) label(g, en ? std::to_wstring(shownVol()) : L"fijo", {x + w - 38, y, 38, 32}, 14, en ? INK : DIM, true);
}
static wstring optName(const Setting& s, const Opt& o) { return s.name == "eq-dirac" && o.id == "0" ? L"Sin Dirac" : o.name; }

static void compact(gp::Graphics& g) {
    playerButton(g, {12, 12, W - 98, 32}); corner(g); cover(g, {W / 2 - 100, 54, 200, 200}, 8);
    wstring a, b, c; titles(a, b, c);
    label(g, a, {16, 264, W - 32, 26}, 17, INK, true); label(g, b, {16, 290, W - 32, 21}, 13.5f, DIM); label(g, c, {16, 310, W - 32, 21}, 13.5f, DIM);
    progress(g, 14, 338, W - 28); transport(g, W / 2, 386, 60, 68); volume(g, 14, 430, W - 28);
    label(g, L"Dirac Live", {16, 478, W - 32, 22}, 12.5f, DIM, true, LEFT);
    auto* d = dirac(); float by = 506, bw = (W - 40) / 2; int n = d ? (int)d->opts.size() : 0;
    for (int i = 0; i < n; ++i) {
        auto& o = d->opts[i]; bool pd = M.pendName == d->name;
        chip(g, DIRAC, i, {16 + (i % 2) * (bw + 8), by + (i / 2) * 44.f, bw, 36}, optName(*d, o), o.id == d->value && !pd, pd && o.id == M.pendValue, M.online);
    }
    if (!n) label(g, !M.online ? L"" : !M.setKnown ? L"Leyendo filtros\u2026" : L"El equipo no informa filtros guardados", {16, by, W - 32, 36}, 13, DIM, false, LEFT);
    label(g, M.msg, {12, H - 30, W - 24, 22}, 12, BAD);
}

static void head(gp::Graphics& g, const wstring& s, float x, float y) { label(g, s, {x, y, 400, 22}, 14.5f, INK, true, LEFT); }

static float pageNow(gp::Graphics& g, float y0) {                     // la columna izquierda queda fija; se desplaza la cola
    const float LW = 236; float y = TOP + 8; wstring a, b, c; titles(a, b, c);
    cover(g, {20, y, LW, LW}, 8); y += LW + 10;
    label(g, a, {16, y, LW + 8, 24}, 16, INK, true); label(g, b, {16, y + 24, LW + 8, 20}, 13, DIM); label(g, c, {16, y + 43, LW + 8, 20}, 13, DIM);
    label(g, M.online ? M.format : L"", {16, y + 63, LW + 8, 18}, 12, OFF); progress(g, 20, y + 92, LW); y += 112;
    float w = (LW - 8) / 2; bool q = M.online && M.streamUrl.empty();
    chip(g, SHUFFLE, 0, {20, y, w, 32}, L"Aleatorio", M.shuffle, false, q);
    chip(g, REPEAT, 0, {28 + w, y, w, 32}, M.repeat == 1 ? L"Repetir tema" : M.repeat == 0 ? L"Repetir todo" : L"Repetir", M.repeat != 2, false, q);
    bool sl = !M.sleep.empty() && M.sleep != "0";
    chip(g, SLEEP, 0, {20, y + 40, LW, 32}, sl ? L"Se apaga en " + widen(M.sleep) + L" min" : L"Apagado autom\u00e1tico: no", sl, false, M.online);
    // Cola
    const float X = 280, QW = W - X - 16, R = 46; gp::RectF area(X, TOP + 34, QW, H - BAR - TOP - 38);
    head(g, L"Lista de temas", X + 6, TOP + 6);
    if (M.queueLen >= 0) label(g, std::to_wstring(M.queueLen) + (M.queueLen == 1 ? L" tema" : L" temas"), {W - 140, TOP + 6, 118, 22}, 12.5f, DIM, false, RIGHT);
    int n = (int)M.queue.size(); float tall = n * R + 34 + 8, view = area.Height;
    if (!M.online || !n) { label(g, !M.online ? L"" : M.queueLen < 0 ? L"Leyendo la lista\u2026" : L"La lista est\u00e1 vac\u00eda", {X + 6, area.Y + 4, QW, 30}, 13, DIM, false, LEFT); return 0; }
    if (gFollow && M.song >= 0) { gFollow = false; gScroll[T_NOW] = max(0.f, min(M.song * R - view / 2 + R / 2, max(0.f, n * R - view))); y0 = gScroll[T_NOW]; }
    g.SetClip(area); gp::RectF old = gClip; gClip = area;
    for (int i = max(0, (int)(y0 / R)); i < n && i * R - y0 < view; ++i) {
        auto& s = M.queue[i]; gp::RectF r(X, area.Y + i * R - y0, QW - 10, R - 2), x(r.GetRight() - 36, r.Y + 7, 30, 30);
        bool cur = s.pos == M.song && M.streamUrl.empty() && M.service != "Capture", hr = hit(QROW, i, r, !M.queueBusy), hx = hit(QDEL, i, x, !M.queueBusy);
        if (cur || hr || hx) box(g, r, 8, hr || hx ? HOVER : CARD);
        if (cur) tri(g, r.X + 14, r.Y + 22, 9, 11, ACC); else label(g, std::to_wstring(s.pos + 1), {r.X, r.Y, 38, r.Height}, 12, OFF);
        label(g, s.title, {r.X + 38, r.Y + 3, r.Width - 80, 21}, 13.5f, cur ? ACC : INK, cur, LEFT);
        label(g, s.artist + (s.album.empty() || s.artist.empty() ? L"" : L" \u00b7 ") + s.album, {r.X + 38, r.Y + 22, r.Width - 80, 18}, 12, DIM, false, LEFT);
        if (hr || hx) { gp::Pen p(hx ? BAD : DIM, 1.8f); float cx = x.X + 15, cy = x.Y + 15; g.DrawLine(&p, cx - 5, cy - 5, cx + 5, cy + 5); g.DrawLine(&p, cx + 5, cy - 5, cx - 5, cy + 5); }
    }
    g.ResetClip(); gClip = old;
    if (n < M.queueLen && !M.queueBusy && n * R - y0 < view * 2) { M.queueBusy = true; loadQueue(n); }
    return tall;
}
static void picture(gp::Graphics& g, gp::RectF r, const string& url, bool fill, float radius) {
    gp::Bitmap* b = thumb(url, fill); gp::GraphicsPath p; rounded(p, r, radius * 2);
    if (!b) { if (fill) { gp::SolidBrush c(HOVER); g.FillPath(&c, &p); } return; }
    if (!fill) { g.DrawImage(b, r); return; }
    gp::TextureBrush tb(b); float k = r.Width / b->GetWidth(); tb.TranslateTransform(r.X, r.Y); tb.ScaleTransform(k, k); g.FillPath(&tb, &p);
}
static bool isTile(const Item& i) { return !i.image.empty() && (i.type == "album" || i.type == "playlist" || i.type == "artist"); }
static void dots(gp::Graphics& g, gp::RectF r, gp::Color c) { gp::SolidBrush b(c); for (int i = -1; i <= 1; ++i) g.FillEllipse(&b, r.X + r.Width / 2 + i * 6 - 1.8f, r.Y + r.Height / 2 - 1.8f, 3.6f, 3.6f); }
static gp::RectF gFindRect;                                          // donde va el campo; vacio = oculto
static float pageMusic(gp::Graphics& g, float y0) {
    const float LW = 176, X = LW + 24, CW = W - X - 20; float view = H - BAR - TOP;
    if (!M.online || !M.srcKnown) { label(g, M.online ? L"Leyendo fuentes\u2026" : L"Sin conexi\u00f3n", {20, TOP + 6, 400, 30}, 13, DIM, false, LEFT); return -1; }
    // Izquierda: las fuentes del equipo. Primero las que se recorren, despues las que solo se activan.
    int n = (int)M.sources.size() + (M.presets.empty() ? 0 : 1); float rh = max(20.f, min(31.f, (view - 64) / max(1, n))), y = TOP + 4;
    auto src = [&](int i, const wstring& name, const string& img, bool live) {
        gp::RectF r(12, y, LW, rh - 2); bool h = hit(SRC, i, r), on = gSrc == i; if (on || h) box(g, r, 8, on ? HOVER : CARD);
        picture(g, {r.X + 8, r.Y + (r.Height - 18) / 2, 18, 18}, img, false, 3);
        label(g, name, {r.X + 34, r.Y, r.Width - 40, r.Height}, 13, live ? ACC : INK, on || live, LEFT); y += rh; };
    auto title = [&](const wchar_t* t) { label(g, t, {20, y, LW, 22}, 11.5f, DIM, true, LEFT); y += 24; };
    title(L"Servicios");
    for (int i = 0; i < (int)M.sources.size(); ++i) if (M.sources[i].input.empty()) src(i, M.sources[i].name, M.sources[i].image, M.sources[i].key.empty() && M.service == narrow(M.sources[i].name));
    if (!M.presets.empty()) src(-2, L"Presets", "", false);
    y += 6; title(L"Entradas");
    for (int i = 0; i < (int)M.sources.size(); ++i) if (!M.sources[i].input.empty()) src(i, M.sources[i].name, M.sources[i].image, M.service == "Capture" && M.t1 == M.sources[i].name);
    gp::Pen sep(CARD, 1); g.DrawLine(&sep, LW + 18, TOP + 4, LW + 18, H - BAR - 6);
    // Derecha: la pagina de la fuente elegida.
    if (gPages.empty()) { label(g, L"Eleg\u00ed una fuente de la izquierda", {X, TOP + 6, CW, 30}, 13.5f, DIM, false, LEFT); return 0; }
    auto pg = gPages.back(); float hx = X;
    if (pg->source >= 0 && pg->source < (int)M.sources.size()) {     // Spotify, HDMI, optica...
        auto& s = M.sources[pg->source]; bool live = s.input.empty() ? M.service == narrow(s.name) : M.service == "Capture" && M.t1 == s.name;
        float cx = X + CW / 2; picture(g, {cx - 36, TOP + 90, 72, 72}, s.image, false, 8); label(g, s.name, {X, TOP + 176, CW, 28}, 18, INK, true);
        label(g, s.input.empty() ? L"La m\u00fasica se elige desde la app de " + s.name : L"Entrada f\u00edsica del equipo", {X, TOP + 206, CW, 22}, 13, DIM);
        chip(g, INPLAY, pg->source, {cx - 90, TOP + 244, 180, 38}, live ? L"Sonando ahora" : s.input.empty() ? L"Reanudar" : L"Usar esta entrada", live);
        return 0;
    }
    if (gPages.size() > 1) { gp::RectF r(X, TOP + 6, 32, 32); if (hit(MBACK, 0, r)) box(g, r, 8, HOVER); gp::Pen p(INK, 2); float cx = r.X + 14, cy = r.Y + 16; g.DrawLine(&p, cx + 4, cy - 6, cx - 2, cy); g.DrawLine(&p, cx - 2, cy, cx + 4, cy + 6); hx += 38; }
    string find = pg->search; for (auto& p : gPages) if (find.empty()) find = p->search;
    float right = X + CW; if (!find.empty()) { right -= 210; gFindRect = {right, TOP + 6, 210, 32}; box(g, gFindRect, 8, CARD); right -= 10; }
    if (!pg->play.empty()) { right -= 104; chip(g, MALL, 0, {right, TOP + 6, 104, 32}, L"Reproducir", false); right -= 10; }
    label(g, pg->title, {hx, TOP + 6, right - hx, 32}, 15.5f, INK, true, LEFT);
    float crumbs = 0;                                                // la ruta: TIDAL > Mi musica > Albumes. Cada tramo se puede tocar
    if (gPages.size() > 1) {
        crumbs = 24; gp::FontFamily ff(L"Segoe UI"); gp::Font f(ff.IsAvailable() ? &ff : gp::FontFamily::GenericSansSerif(), 12, gp::FontStyleRegular, gp::UnitPixel);
        int last = (int)gPages.size() - 1, first = 0; vector<float> ws(last + 1); float sum = 0;
        for (int i = 0; i <= last; ++i) { gp::RectF b; g.MeasureString(gPages[i]->title.c_str(), -1, &f, gp::PointF(0, 0), &b); ws[i] = min(170.f, b.Width + 2); sum += ws[i] + 14; }
        while (sum > CW && first < last) sum -= ws[first++] + 14;     // si no entra, se ven los tramos finales
        float x = X; for (int i = first; i <= last; ++i) {
            gp::RectF r(x, TOP + 42, ws[i], 20); bool h = i < last && hit(MCRUMB, i, r); label(g, gPages[i]->title, r, 12, h ? ACC : i == last ? INK : DIM, false, LEFT); x += ws[i];
            if (i < last) { label(g, L"\u203a", {x - 2, TOP + 41, 16, 20}, 13, OFF); x += 14; } }
    }
    gp::RectF area(X - 4, TOP + 46 + crumbs, CW + 8, view - 48 - crumbs); gp::RectF old = gClip; gClip = area; g.SetClip(area);
    float top = area.Y - y0; y = top; const int COLS = 4; const float TW = (CW - 30) / COLS, TH = TW + 42; int col = 0; auto& v = pg->items;
    auto seen = [&](float a, float h) { return a + h > area.Y && a < area.GetBottom(); };
    for (int i = 0; i < (int)v.size(); ++i) {
        auto& t = v[i]; bool tile = isTile(t); if (!tile && col) { y += TH; col = 0; }
        if (tile) {
            gp::RectF r(X + col * (TW + 10), y, TW, TH - 8);
            if (seen(y, TH)) {
                bool h = hit(MITEM, i, r); gp::RectF pr(r.X + TW - 36, r.Y + TW - 36, 30, 30), mr(r.X + TW - 28, r.Y + TW + 6, 28, 24);
                bool hp = !t.play.empty() && !t.key.empty() && hit(MPLAY, i, pr), hm = !t.menu.empty() && hit(MMENU, i, mr); h = h || hp || hm;
                picture(g, {r.X, r.Y, TW, TW}, t.image, true, 8);
                if (h && !t.play.empty()) { gp::SolidBrush b(hp || t.key.empty() ? ACC : gp::Color(225, 22, 24, 28)); g.FillEllipse(&b, pr); tri(g, pr.X + 11, pr.Y + 15, 11, 13, hp || t.key.empty() ? ACCINK : INK); }
                float tw = TW - (h && !t.menu.empty() ? 30 : 0);
                label(g, t.t1, {r.X, r.Y + TW + 2, tw, 19}, 13, h ? ACC : INK, true, LEFT); label(g, t.t2, {r.X, r.Y + TW + 19, tw, 17}, 11.5f, DIM, false, LEFT);
                if (h && !t.menu.empty()) dots(g, mr, hm ? ACC : DIM);
            }
            if (++col == COLS) { col = 0; y += TH; }
            continue;
        }
        if (t.type == "heading") {
            if (seen(y, 36)) { label(g, t.t1, {X, y + 8, CW - 90, 24}, 14, INK, true, LEFT);
                if (!t.key.empty()) { gp::RectF r(X + CW - 84, y + 6, 80, 26); bool h = hit(MITEM, i, r); label(g, L"Ver m\u00e1s", r, 12.5f, h ? ACC : DIM, false, RIGHT); } }
            y += 38; continue;
        }
        bool two = !t.t2.empty(), pic = !t.image.empty(), act = !t.key.empty() || !t.play.empty(); float R = two || pic ? 48.f : 38.f;
        if (seen(y, R)) {
            gp::RectF r(X, y, CW, R - 2); bool h = act && hit(MITEM, i, r); gp::RectF mr(r.GetRight() - 34, r.Y + (r.Height - 28) / 2, 28, 28), pr(mr.X - (t.menu.empty() ? 0 : 32), mr.Y, 28, 28);
            bool hp = !t.play.empty() && !t.key.empty() && hit(MPLAY, i, pr), hm = !t.menu.empty() && hit(MMENU, i, mr); h = h || hp || hm; if (h) box(g, r, 8, CARD);
            float tx = r.X + 10; if (pic) { picture(g, {r.X + 5, r.Y + 5, 36, 36}, t.image, true, 5); tx = r.X + 52; }
            float tw = r.GetRight() - tx - 76;
            label(g, t.t1, {tx, r.Y + (two ? 4 : 0), tw, two ? 21 : r.Height}, 13.5f, act ? INK : DIM, false, LEFT); if (two) label(g, t.t2, {tx, r.Y + 24, tw, 17}, 12, DIM, false, LEFT);
            if (!t.key.empty() && t.play.empty() && t.menu.empty()) { gp::Pen p(DIM, 1.8f); float cx = r.GetRight() - 18, cy = r.Y + r.Height / 2; g.DrawLine(&p, cx - 2, cy - 4, cx + 2, cy); g.DrawLine(&p, cx + 2, cy, cx - 2, cy + 4); }
            else if (h && !t.play.empty()) tri(g, pr.X + 10, pr.Y + 14, 10, 12, hp || t.key.empty() ? ACC : INK);
            if (!t.menu.empty()) dots(g, mr, hm ? ACC : h ? INK : OFF);
        }
        y += R;
    }
    if (col) y += TH;
    if (pg->busy) { label(g, L"Cargando\u2026", {X, y, CW, 34}, 13, DIM, false, LEFT); y += 36; }
    else if (!pg->error.empty()) { label(g, pg->error, {X, y, CW, 34}, 13, BAD, false, LEFT); y += 36; }
    else if (pg->loaded && v.empty()) { label(g, pg->q.empty() ? L"No hay nada para mostrar" : L"Sin resultados", {X, y, CW, 34}, 13, DIM, false, LEFT); y += 36; }
    g.ResetClip(); gClip = old;
    if (!pg->busy && !pg->next.empty() && y - area.GetBottom() < view) loadPage(pg, true);
    return !pg->loaded ? -1 : y - top + 52 + crumbs;
}
static wstring why(const Setting& s) {                               // que falta para poder usar un ajuste
    auto* u = unmet(M, s); if (!u) return L"";
    auto* o = M.find(u->first); wstring v = u->second == o->on() && o->cls == "boolean" ? L"encendido" : u->second == o->off() && o->cls == "boolean" ? L"apagado" : widen(u->second);
    for (auto& k : o->opts) if (o->cls == "list" && k.id == u->second) v = L"en \u00ab" + k.name + L"\u00bb";
    return L"Requiere \u00ab" + o->title + L"\u00bb " + v;
}
static float pageSound(gp::Graphics& g, float y0) {
    float y = TOP + 6 - y0;
    if (!M.setKnown) { label(g, M.online ? L"Leyendo ajustes\u2026" : L"Sin conexi\u00f3n", {20, y, 400, 30}, 13, DIM, false, LEFT); return 0; }
    const float X = 300, CW = W - X - 40;
    for (int i = 0; i < (int)M.set.size(); ++i) {
        auto& s = M.set[i]; if (s.cls == "button") continue;         // "Restaurar todo" se deja para la app oficial
        wstring need = why(s); bool en = M.online && need.empty(), pd = M.pendName == s.name;
        int cols = s.opts.size() > 3 || s.opts.size() < 3 ? 2 : 3, rows = s.cls == "list" ? ((int)s.opts.size() + cols - 1) / cols : 1;
        float h = rows * 42.f + 16; gp::RectF card(20, y, W - 48, h - 6);
        box(g, card, 8, BARBG);
        label(g, s.title, {34, card.Y + (need.empty() ? 0 : -8), X - 44, 52}, 14, en ? INK : DIM, true, LEFT);
        if (!need.empty()) label(g, need, {34, card.Y + 27, X - 40, 18}, 11.5f, DIM, false, LEFT);
        float cy = card.Y + 8;
        if (s.cls == "list") {
            float w = (CW - (cols - 1) * 8) / cols;
            for (int k = 0; k < (int)s.opts.size(); ++k) { auto& o = s.opts[k];
                chip(g, OPT, i * 100 + k, {X + (k % cols) * (w + 8), cy + (k / cols) * 42.f, w, 34}, optName(s, o), o.id == s.value && !pd, pd && o.id == M.pendValue, en);
            }
        } else if (s.cls == "boolean") {
            bool on = (pd ? M.pendValue : s.value) == s.on(); gp::RectF t(X + CW - 52, cy + 4, 48, 26);
            bool ho = hit(TOGGLE, i, t, en); box(g, t, 13, on ? (en ? ACC : HOVER) : ho ? OFF : HOVER);
            gp::SolidBrush k(!en ? OFF : on ? ACCINK : INK); g.FillEllipse(&k, on ? t.X + 25 : t.X + 3, t.Y + 3, 20.f, 20.f);
            label(g, pd ? L"Cambiando\u2026" : on ? L"Encendido" : L"Apagado", {X, cy, CW - 62, 34}, 13, en ? INK : DIM, false, RIGHT);
        } else if (s.cls == "range" && s.mx > s.mn) {
            bool dr = gDrag == 2 && gDown.arg == i; double v = dr ? gRangeShown : atof((pd ? M.pendValue : s.value).c_str());
            plusMinus(g, RDOWN, i, {X, cy, 30, 34}, false, en); plusMinus(g, RUP, i, {X + CW - 104, cy, 30, 34}, true, en);
            slider(g, RSLIDER, i, {X + 34, cy, CW - 142, 34}, (float)((v - s.mn) / (s.mx - s.mn)), en, false, dr);
            label(g, num(v, s.units, s.mn < 0), {X + CW - 74, cy, 74, 34}, 13.5f, en ? INK : DIM, true, RIGHT);
        } else if (double lo = 0, hi = 0; s.cls == "dual-range" && s.mx > s.mn && pair(pd ? M.pendValue : s.value, lo, hi)) {
            int dr = (gDrag == 5 || gDrag == 6) && gDown.arg == i ? gDrag : 0; if (dr) { lo = gLimLo; hi = gLimHi; }
            gp::RectF r(X, cy, CW - 104, 34); bool ho = hit(RLIMITS, i, r, en); float x0 = r.X + 7, w = r.Width - 14, my = cy + 17;
            float a = x0 + w * (float)((lo - s.mn) / (s.mx - s.mn)), b = x0 + w * (float)((hi - s.mn) / (s.mx - s.mn));
            box(g, {x0, my - 2, w, 4}, 2, HOVER);
            if (en) { box(g, {a, my - 2, max(4.f, b - a), 4}, 2, ACC); gp::SolidBrush k(INK);
                float qa = ho || dr == 5 ? 8.f : 7.f, qb = ho || dr == 6 ? 8.f : 7.f; g.FillEllipse(&k, a - qa, my - qa, 2 * qa, 2 * qa); g.FillEllipse(&k, b - qb, my - qb, 2 * qb, 2 * qb); }
            label(g, num(lo, L"", false) + L" a " + num(hi, s.units, false), {X + CW - 100, cy, 100, 34}, 13.5f, en ? INK : DIM, true, RIGHT);
        } else {
            wstring v = widen(s.value); size_t c = v.find(L','); if (c != wstring::npos) v = v.substr(0, c) + L" a " + v.substr(c + 1);
            label(g, v + (s.units.empty() ? L"" : L" " + s.units), {X, cy, CW - 4, 34}, 13.5f, DIM, false, RIGHT);
        }
        y += h;
    }
    return y + y0 - TOP + 8;
}
static void full(gp::Graphics& g) {
    static const wchar_t* names[TABS] = {L"Reproduciendo", L"M\u00fasica", L"Sonido"};
    playerButton(g, {12, 11, 262, 34}); corner(g);
    for (int i = 0; i < TABS; ++i) {
        gp::RectF r(284 + i * 130.f, 10, 126, 38); bool h = hit(TAB, i, r), on = gTab == i;
        if (h && !on) box(g, r, 8, CARD);
        label(g, names[i], r, 14, on ? INK : DIM, on); if (on) box(g, {r.X + 14, 45, r.Width - 28, 3}, 1.5f, ACC);
    }
    float view = H - BAR - TOP; gClip = {0, TOP, W, view}; g.SetClip(gClip); float& sc = gScroll[gTab];
    float t = gTab == T_NOW ? pageNow(g, sc) : gTab == T_MUSIC ? pageMusic(g, sc) : pageSound(g, sc);
    g.ResetClip(); gClip = {0, 0, W, H}; gTall[gTab] = t;
    float mx = max(0.f, t - view); if (t < 0) mx = 0; else if (sc > mx) { sc = mx; refresh(); }
    if (mx > 0) { float k = max(30.f, view * view / t); box(g, {W - 9, TOP + 2 + (view - k - 4) * sc / mx, 4, k}, 2, OFF); }
    // Barra fija
    gp::SolidBrush bb(BARBG); float y = H - BAR; g.FillRectangle(&bb, 0.f, y, W, BAR); wstring a, b, c; titles(a, b, c);
    if (M.online && M.total > 0 && gTab != T_NOW) {                  // en las otras hojas, el avance va sobre la barra
        seekBar(g, 1, 0, y, W, false); label(g, clock(elapsed()) + L" / " + clock(M.total), {78, y + 62, 156, 16}, 11, gDrag == 4 ? ACC : DIM, false, LEFT); }
    cover(g, {14, y + 14, 56, 56}, 6); label(g, a, {78, y + 20, 156, 22}, 13.5f, INK, true, LEFT); label(g, b, {78, y + 42, 156, 20}, 12, DIM, false, LEFT);
    transport(g, 306, y + 42, 48, 50); volume(g, 378, y + 26, 222);
    auto* d = dirac(); wstring n = L"\u2014"; bool pd = d && M.pendName == d->name;
    if (d) for (auto& o : d->opts) if (o.id == (pd ? M.pendValue : d->value)) n = optName(*d, o);
    gp::RectF r(612, y + 26, 134, 34); bool en = M.online && d && !d->opts.empty();
    label(g, L"Dirac Live", {612, y + 8, 134, 16}, 11, DIM); bool h = hit(DIRACMENU, 0, r, en); box(g, r, 8, h ? HOVER : CARD);
    if (pd) { gp::GraphicsPath p; gp::RectF q = r; q.Inflate(-1, -1); rounded(p, q, 14); gp::Pen o(ACC, 2); g.DrawPath(&o, &p); }
    label(g, n, {r.X + 8, r.Y, r.Width - 28, r.Height}, fitSize(g, n, r.Width - 28, 13.5f, true), !en ? OFF : d->value != "0" ? ACC : INK, true, LEFT); chevron(g, r.GetRight() - 14, r.Y + 17, DIM);
    label(g, M.msg, {240, y + 70, W - 256, 18}, 12, BAD);
}
static void paint(gp::Graphics& g) {
    g.SetSmoothingMode(gp::SmoothingModeAntiAlias); g.SetTextRenderingHint(gp::TextRenderingHintAntiAliasGridFit);
    g.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
    g.Clear(BG); g.ScaleTransform(gScale, gScale); gHits.clear(); gClip = {0, 0, W, H};
    gFindRect = {}; if (gFull) full(g); else compact(g);
}

// ---------------------------------------------------------------- 6) ventana

static INT_PTR CALLBACK hostDlg(HWND d, UINT m, WPARAM w, LPARAM) {
    if (m == WM_INITDIALOG) { SetDlgItemTextW(d, IDC_HOST, widen(addr().host).c_str()); return TRUE; }
    if (m == WM_COMMAND && LOWORD(w) == IDCANCEL) { EndDialog(d, 0); return TRUE; }
    if (m == WM_COMMAND && LOWORD(w) == IDOK) {
        wchar_t b[256]; GetDlgItemTextW(d, IDC_HOST, b, 256); Addr a;
        if (!parseAddr(narrow(b), a)) { MessageBoxW(d, L"Escrib\u00ed una direcci\u00f3n como 192.168.1.50", L"Control Node", MB_ICONINFORMATION); return TRUE; }
        EndDialog(d, 1); connectTo(a); return TRUE;
    }
    return FALSE;
}
// Menu unico, en forma de arbol: el equipo conectado con sus fuentes y presets debajo, los demas
// equipos encontrados, y las opciones para buscar o escribir la IP.
static wstring menuText(wstring s) { for (size_t i = 0; (i = s.find(L'&', i)) != wstring::npos; i += 2) s.insert(i, 1, L'&'); return s; }
static void chooseMenu(bool afterScan) {
    HMENU m = CreatePopupMenu(); Addr cur = addr(); auto in = M.inputs, pr = M.presets; auto found = gFound;
    const wstring T1 = L"        ", T2 = L"                ";
    auto add = [&](UINT id, const wstring& t, bool check = false, bool on = true) { AppendMenuW(m, MF_STRING | (check ? MF_CHECKED : 0) | (on ? 0 : MF_GRAYED), id, t.c_str()); };
    if (!cur.host.empty()) {
        add(3, menuText(M.player) + L"   " + widen(cur.host) + (M.online ? L"" : L"   (sin conexi\u00f3n)")); SetMenuDefaultItem(m, 3, FALSE);
        if (M.online && !gFull) {                                // con hojas, las fuentes estan en Musica
            if (!M.srcKnown) add(0, T1 + L"Leyendo fuentes\u2026", false, false);
            for (size_t i = 0; i < in.size(); ++i) add(100 + (UINT)i, T1 + menuText(in[i].name), M.service == "Capture" && M.t1 == in[i].name);
            if (!pr.empty()) add(0, T1 + L"Presets", false, false);
            for (size_t i = 0; i < pr.size(); ++i) add(1000 + (UINT)i, T2 + menuText(pr[i].name));
            loadSources();                                       // queda al dia para la proxima vez
        }
    }
    for (size_t i = 0; i < found.size(); ++i) if (!(found[i].a == cur)) add(10 + (UINT)i, menuText(found[i].name) + L"   " + widen(found[i].a.host));
    if (GetMenuItemCount(m) > 0) AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    add(1, afterScan ? L"Buscar otra vez" : L"Buscar equipos en la red"); add(2, L"Escribir la direcci\u00f3n IP\u2026");
    POINT p{(LONG)(12 * gScale), (LONG)(46 * gScale)}; ClientToScreen(gWnd, &p);
    int c = TrackPopupMenu(m, TPM_RETURNCMD, p.x, p.y, 0, gWnd, nullptr); DestroyMenu(m);
    if (c == 1) search(true);
    else if (c == 2) DialogBoxW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_HOST), gWnd, hostDlg);
    else if (c == 3) { if (!M.online) connectTo(cur); }
    else if (c >= 1000 && c - 1000 < (int)pr.size()) send(pr[c - 1000].path);
    else if (c >= 100 && c < 1000 && c - 100 < (int)in.size()) send(in[c - 100].path);
    else if (c >= 10 && c < 100 && c - 10 < (int)found.size()) connectTo(found[c - 10].a);
}
static void seekTo(int sec) {
    if (!M.online || !M.canSeek) return;
    sec = max(0, min(M.total - 1, sec)); M.secs = sec; M.secsAt = GetTickCount64(); refresh();
    send("/Play?seek=" + std::to_string(sec), "seek");
}
static void setVolume(int v) {
    if (!M.online || M.volume < 0) return;
    v = min(100, max(0, v)); if (v == shownVol()) return;
    gVolShown = v; gVolHold = GetTickCount64() + 2500; refresh();
    send("/Volume?level=" + std::to_string(v), "vol");
}
static string rangeText(const Setting& s, double v) {
    v = min(s.mx, max(s.mn, s.mn + s.step * round((v - s.mn) / s.step))); char b[40]; snprintf(b, sizeof b, "%g", v); return b;
}
static void diracMenu() {
    auto* d = dirac(); if (!d) return; HMENU m = CreatePopupMenu(); vector<Opt> o = d->opts;
    for (size_t i = 0; i < o.size(); ++i) AppendMenuW(m, MF_STRING | (o[i].id == d->value ? MF_CHECKED : 0), i + 1, optName(*d, o[i]).c_str());
    POINT p{(LONG)(612 * gScale), (LONG)((H - BAR + 22) * gScale)}; ClientToScreen(gWnd, &p);
    int c = TrackPopupMenu(m, TPM_RETURNCMD | TPM_BOTTOMALIGN, p.x, p.y, 0, gWnd, nullptr); DestroyMenu(m);
    if (c > 0) change("eq-dirac", o[c - 1].id);
}
// La posicion de la hoja Musica se guarda en config.ini, seccion [musica], y se retoma al abrir la app.
static void savePlace() {
    WritePrivateProfileStringW(L"musica", nullptr, nullptr, gIni.c_str());
    auto put = [](const wstring& k, const string& v) { WritePrivateProfileStringW(L"musica", k.c_str(), widen(v).c_str(), gIni.c_str()); };
    if (gSrcId.empty()) return;
    put(L"equipo", addr().host); put(L"fuente", urlEncode(gSrcId));
    int n = 0; if (gSrc >= 0 && !M.sources[gSrc].key.empty()) for (auto& p : gPages) { if (n == 12) break; wstring k = std::to_wstring(n++);
        put(L"clave" + k, urlEncode(p->key)); put(L"titulo" + k, urlEncode(narrow(p->title))); if (!p->q.empty()) put(L"busca" + k, urlEncode(p->q)); }
}
static string urlDecode(const string& s) { string o; for (size_t i = 0; i < s.size(); ++i) if (s[i] == '%' && i + 2 < s.size()) { o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; } else o += s[i]; return o; }
static void show(std::shared_ptr<Page> p) {                          // entra a una pagina, recordando donde estaba la anterior
    if (!gPages.empty()) gPages.back()->scroll = gScroll[T_MUSIC];
    gPages.push_back(p); gScroll[T_MUSIC] = 0; gHot = {}; savePlace(); refresh();
}
static void goTo(int level) {                                        // vuelve a un tramo de la ruta
    if (gTab != T_MUSIC || level < 0 || level + 1 >= (int)gPages.size()) return;
    gPages.resize(level + 1); auto p = gPages.back(); gScroll[T_MUSIC] = p->scroll; gHot = {}; savePlace(); refresh();
    if (!p->loaded && !p->key.empty()) loadPage(p, false);
}
static void goBack() { goTo((int)gPages.size() - 2); }
static void openKey(const string& key, const wstring& title, const string& q = "") {
    auto p = std::make_shared<Page>(); p->key = key; p->title = title; p->q = q; show(p); loadPage(p, false);
}
static void openSource(int i) {
    string id = sourceId(i); if (id.empty() || (id == gSrcId && !gPages.empty())) return;     // ya esta elegida: no se pierde el lugar
    if (!gSrcId.empty() && !gPages.empty()) gPlaces[gSrcId] = {gPages, gScroll[T_MUSIC]};
    gPages.clear(); gSrc = i; gSrcId = id; gHot = {}; if (gFind) SetWindowTextW(gFind, L"");
    auto was = gPlaces.find(id);
    if (i != -2 && was != gPlaces.end()) { gPages = was->second.pages; gScroll[T_MUSIC] = was->second.scroll; savePlace(); refresh(); return; }
    if (i == -2) { auto p = std::make_shared<Page>(); p->title = L"Presets"; p->loaded = true; for (auto& s : M.presets) { Item t; t.type = "audio"; t.play = s.path; t.image = s.image; t.t1 = s.name; p->items.push_back(t); } show(p); return; }
    if (i < 0 || i >= (int)M.sources.size()) return;
    if (!M.sources[i].key.empty()) openKey(M.sources[i].key, M.sources[i].name);
    else { auto p = std::make_shared<Page>(); p->source = i; p->loaded = true; show(p); }
}
static void sourcesChanged() {                                       // llego la lista de fuentes
    if (!gSrcId.empty()) {                                           // reubica la elegida por si cambio el orden
        int n = gSrcId == "presets" && !M.presets.empty() ? -2 : -1;
        for (int i = 0; i < (int)M.sources.size(); ++i) if (sourceId(i) == gSrcId) n = i;
        gSrc = n; if (n == -1) { gPages.clear(); gSrcId.clear(); } else if (!gPages.empty() && gPages[0]->source >= 0) gPages[0]->source = n;
        return;
    }
    auto read = [](const wstring& k) { static wchar_t b[8192]; GetPrivateProfileStringW(L"musica", k.c_str(), L"", b, 8192, gIni.c_str()); return urlDecode(narrow(b)); };
    if (!gPages.empty() || read(L"equipo") != addr().host) return;   // recien abierta: retoma el ultimo lugar
    string id = read(L"fuente"); int src = -1;
    for (int i = 0; i < (int)M.sources.size(); ++i) if (!id.empty() && sourceId(i) == id) src = i;
    if (src < 0 || M.sources[src].key.empty()) return;
    for (int n = 0; n < 12; ++n) { wstring k = std::to_wstring(n); auto p = std::make_shared<Page>(); p->key = read(L"clave" + k); if (p->key.empty()) break;
        p->title = widen(read(L"titulo" + k)); p->q = read(L"busca" + k); gPages.push_back(p); }
    if (gPages.empty()) return;
    gSrc = src; gSrcId = id; loadPage(gPages.back(), false);
}
static void doSearch() {
    wchar_t b[200]; GetWindowTextW(gFind, b, 200); string q = narrow(b), key; q.erase(0, q.find_first_not_of(' '));
    for (auto i = gPages.rbegin(); i != gPages.rend() && key.empty(); ++i) key = (*i)->search;
    if (q.empty() || key.empty()) return;
    if (!gPages.back()->q.empty()) gPages.pop_back();                 // una busqueda nueva reemplaza a la anterior
    openKey(key, L"\u00ab" + widen(q) + L"\u00bb", q); gPages.back()->search = key; SetFocus(gWnd);
}
// El menu de cada tema o album lo arma el propio servicio: agregar a la lista, favoritos, ir al artista...
static void itemMenu(const string& key) {
    int gen = gGen; Addr a = addr(); POINT pt; GetCursorPos(&pt);
    gNav.add("menu", [=] {
        if (gen != gGen) return;
        Resp r = get(a, "/Browse?key=" + urlEncode(key), 15000); struct Op { wstring name; string type, url, key; }; vector<Op> ops;
        for (size_t p = 0; r.ok();) { Elem e = findElem(r.body, "item", p); if (!e.ok()) break; p = e.end;
            Op o{widen(attr(e.tag, "text")), attr(e.tag, "type"), attr(e.tag, "actionURL"), attr(e.tag, "browseKey")};
            if (o.url.empty()) o.url = attr(e.tag, "playURL");
            if (!o.name.empty() && ((!o.url.empty() && o.url[0] == '/') || !o.key.empty())) ops.push_back(o); }
        ui(gen, [=] {
            if (ops.empty()) { M.msg = L"El servicio no ofrece opciones para esto"; refresh(); return; }
            HMENU m = CreatePopupMenu(); for (size_t i = 0; i < ops.size(); ++i) AppendMenuW(m, MF_STRING, i + 1, menuText(ops[i].name).c_str());
            int c = TrackPopupMenu(m, TPM_RETURNCMD, pt.x, pt.y, 0, gWnd, nullptr); DestroyMenu(m); if (c < 1) return;
            auto& o = ops[c - 1];
            if (o.type.find("delete") != string::npos && o.type.find("favourite") == string::npos &&
                MessageBoxW(gWnd, (L"\u00bfConfirm\u00e1s \u00ab" + o.name + L"\u00bb?").c_str(), L"Control Node", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
            if (!o.url.empty()) send(o.url); else openKey(o.key, o.name);
        });
    });
}
static void act(int id, int arg = 0) {
    auto st = [&](int i) -> const Setting* { return i >= 0 && i < (int)M.set.size() ? &M.set[i] : nullptr; };
    bool radio = !M.streamUrl.empty();
    if (id == PLAYER) { chooseMenu(false); return; }
    if (id == PIN) { gTop = !gTop; saveCfg(L"visible", gTop ? L"1" : L"0"); SetWindowPos(gWnd, gTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE); refresh(); return; }
    if (id == MODE) { gFull = !gFull; gFollow = true; saveCfg(L"compacto", gFull ? L"0" : L"1"); layout(); if (gFull && M.online && M.pid != M.queuePid) loadQueue(0); refresh(); return; }
    if (id == TAB) { gTab = arg; if (M.online) { if (arg == T_SOUND) pollMenu(); if (arg == T_MUSIC && !M.srcKnown) loadSources(); } refresh(); return; }
    if (!M.online) return;
    switch (id) {
    case BACK: if (!radio || !M.backUrl.empty()) send(radio ? M.backUrl : "/Back"); break;
    case SKIP: if (!radio || !M.skipUrl.empty()) send(radio ? M.skipUrl : "/Skip"); break;
    case PLAY: send(M.playing() ? "/Pause" : "/Play"); break;
    case MUTE: if (M.volume >= 0) send(M.mute ? "/Volume?mute=0" : "/Volume?mute=1"); break;
    case VDOWN: setVolume(shownVol() - 2); break;
    case VUP: setVolume(shownVol() + 2); break;
    case SHUFFLE: send(M.shuffle ? "/Shuffle?state=0" : "/Shuffle?state=1"); break;
    case REPEAT: send("/Repeat?state=" + std::to_string(M.repeat == 2 ? 0 : M.repeat == 0 ? 1 : 2)); break;   // no, todo, tema
    case SLEEP: send("/Sleep"); break;
    case DIRACMENU: diracMenu(); break;
    case DIRAC: if (auto* d = dirac()) if (arg < (int)d->opts.size()) change(d->name, string(d->opts[arg].id)); break;
    case QROW: if (arg < (int)M.queue.size()) send("/Play?id=" + std::to_string(M.queue[arg].pos)); break;
    case QDEL:                                                        // las posiciones se corren: se espera la lista nueva
        if (arg < (int)M.queue.size() && !M.queueBusy) { M.queueBusy = true; send("/Delete?id=" + std::to_string(M.queue[arg].pos), "", [] { loadQueue(0); }); } break;
    case SRC: openSource(arg); break;
    case MBACK: goBack(); break;
    case MCRUMB: goTo(arg); break;
    case MALL: if (!gPages.empty()) send(gPages.back()->play); break;
    case INPLAY: if (arg < (int)M.sources.size()) send(M.sources[arg].path); break;
    case MITEM: case MPLAY: case MMENU: {
        if (gPages.empty() || arg >= (int)gPages.back()->items.size()) break;
        Item t = gPages.back()->items[arg];
        if (id == MMENU) itemMenu(t.menu);
        else if (id == MPLAY) send(t.play);
        else if (!t.key.empty()) openKey(t.key, t.t1);
        else if (!t.autoplay.empty()) send(t.autoplay);              // suena este tema y siguen los demas del album
        else if (!t.play.empty()) send(t.play);
        break; }
    case OPT: if (auto* s = st(arg / 100)) if (arg % 100 < (int)s->opts.size()) change(string(s->name), string(s->opts[arg % 100].id)); break;
    case TOGGLE: if (auto* s = st(arg)) change(string(s->name), s->value == s->on() ? s->off() : s->on()); break;
    case RDOWN: case RUP: if (auto* s = st(arg)) change(string(s->name), rangeText(*s, atof(s->value.c_str()) + (id == RUP ? s->step : -s->step))); break;
    }
}
static Hit at(LPARAM l) {
    float x = GET_X_LPARAM(l) / gScale, y = GET_Y_LPARAM(l) / gScale;
    for (size_t i = gHits.size(); i-- > 0;) if (gHits[i].r.Contains(x, y)) return gHits[i];
    return {};
}
static bool same(const Hit& a, const Hit& b) { return a.id == b.id && a.arg == b.arg; }
static void scrollBy(float d) { gScroll[gTab] = max(0.f, min(gScroll[gTab] + d, max(0.f, gTall[gTab] - (H - BAR - TOP)))); gHot = {}; refresh(); }
static float gGrab = 0;                                              // distancia entre el cursor y la perilla

// Campo de busqueda: Enter busca, Esc vuelve a la ventana. Se mueve y se oculta segun la pagina.
static LRESULT CALLBACK findProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (m == WM_KEYDOWN && w == VK_RETURN) { doSearch(); return 0; }
    if (m == WM_KEYDOWN && w == VK_ESCAPE) { SetFocus(gWnd); return 0; }
    if (m == WM_CHAR && (w == 13 || w == 27)) return 0;
    if (m == WM_MOUSEWHEEL) return SendMessageW(gWnd, m, w, l);
    return DefSubclassProc(h, m, w, l);
}
static void placeFind() {
    static RECT last{}; static float fs = 0; bool on = gFindRect.Width > 0;
    if (fs != gScale) { fs = gScale; if (gFindFont) DeleteObject(gFindFont);
        gFindFont = CreateFontW(-(int)lround(13.5f * gScale), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI"); SendMessageW(gFind, WM_SETFONT, (WPARAM)gFindFont, TRUE); last = {}; }
    if (!on) { if (IsWindowVisible(gFind)) { if (GetFocus() == gFind) SetFocus(gWnd); ShowWindow(gFind, SW_HIDE); } return; }
    RECT r{(LONG)((gFindRect.X + 12) * gScale), (LONG)((gFindRect.Y + 7) * gScale), (LONG)((gFindRect.GetRight() - 10) * gScale), (LONG)((gFindRect.GetBottom() - 6) * gScale)};
    if (memcmp(&r, &last, sizeof r)) { last = r; MoveWindow(gFind, r.left, r.top, r.right - r.left, r.bottom - r.top, TRUE); }
    if (!IsWindowVisible(gFind)) ShowWindow(gFind, SW_SHOWNA);
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CALL: { std::unique_ptr<std::function<void()>> f((std::function<void()>*)l); (*f)(); return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r);
        if (r.right > 0 && r.bottom > 0) { gp::Bitmap b(r.right, r.bottom, PixelFormat32bppPARGB); { gp::Graphics g(&b); paint(g); } gp::Graphics s(dc); s.DrawImage(&b, 0, 0, r.right, r.bottom); }
        EndPaint(h, &ps); placeFind(); return 0; }
    case WM_CTLCOLOREDIT: SetTextColor((HDC)w, RGB(238, 239, 242)); SetBkColor((HDC)w, RGB(36, 39, 45)); return (LRESULT)gFindBg;
    case WM_XBUTTONUP: if (GET_XBUTTON_WPARAM(w) == XBUTTON1) goBack(); return TRUE;
    case WM_MOUSEMOVE: {
        if (gDrag) {
            float t = max(0.f, min(1.f, (GET_X_LPARAM(l) / gScale - gGrab - gTrack.X - 7) / (gTrack.Width - 14)));
            if (gDrag == 1) setVolume((int)lround(t * 100));
            else if (gDrag >= 5) { if (gDown.arg < (int)M.set.size()) { auto& s = M.set[gDown.arg]; double v = round(s.mn + t * (s.mx - s.mn));
                if (gDrag == 5) gLimLo = max(s.mn, min(v, gLimHi - s.gap)); else gLimHi = min(s.mx, max(v, gLimLo + s.gap)); refresh(); } }
            else if (gDrag == 4) { gSeekTo = min(M.total, (int)lround(t * M.total)); refresh(); }
            else if (gDown.arg < (int)M.set.size()) { auto& s = M.set[gDown.arg]; gRangeShown = atof(rangeText(s, s.mn + t * (s.mx - s.mn)).c_str()); refresh(); }
            return 0; }
        Hit n = at(l); if (!same(n, gHot)) { gHot = n; refresh(); TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0}; TrackMouseEvent(&t); } return 0; }
    case WM_MOUSELEAVE: gHot = {}; refresh(); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        Hit k = at(l); if (!k.en) k = {}; gDown = k; SetFocus(h); SetCapture(h);
        if (k.id == SEEK) {                                          // aca si vale tocar en cualquier punto
            gDrag = 4; gGrab = 0; gTrack = k.r; gTrack.X -= 7; gTrack.Width += 14;
            gSeekTo = (int)lround(max(0.f, min(1.f, (GET_X_LPARAM(l) / gScale - k.r.X) / k.r.Width)) * M.total); refresh(); return 0;
        }
        if (k.id == RLIMITS && k.arg < (int)M.set.size()) {          // hay que tomar una de las dos perillas
            auto& s = M.set[k.arg]; if (!M.pendName.empty() || !pair(s.value, gLimLo, gLimHi)) return 0;
            float x = GET_X_LPARAM(l) / gScale, x0 = k.r.X + 7, w = k.r.Width - 14;
            float a = x0 + w * (float)((gLimLo - s.mn) / (s.mx - s.mn)), b = x0 + w * (float)((gLimHi - s.mn) / (s.mx - s.mn)); bool low = fabs(x - a) < fabs(x - b);
            if (fabs(x - (low ? a : b)) <= 14) { gDrag = low ? 5 : 6; gGrab = x - (low ? a : b); gTrack = k.r; } return 0;
        }
        if (k.id == VSLIDER || k.id == RSLIDER) {
            // Solo se arrastra desde la perilla. Un clic suelto en la barra mueve un paso:
            // asi un clic errado no manda el volumen al maximo.
            const Setting* s = k.id == RSLIDER && k.arg < (int)M.set.size() ? &M.set[k.arg] : nullptr;
            float t = s ? (float)((atof(s->value.c_str()) - s->mn) / (s->mx - s->mn)) : shownVol() / 100.f, x = GET_X_LPARAM(l) / gScale, kx = k.r.X + 7 + (k.r.Width - 14) * t;
            if (fabs(x - kx) <= 12) { gDrag = s ? 2 : 1; gGrab = x - kx; gTrack = k.r; if (s) gRangeShown = atof(s->value.c_str()); }
            else act(s ? (x > kx ? RUP : RDOWN) : (x > kx ? VUP : VDOWN), k.arg);
        } return 0; }
    case WM_LBUTTONUP: {
        Hit d = gDown; int dr = gDrag; gDrag = 0; ReleaseCapture();
        if (dr == 2 && d.arg < (int)M.set.size()) { auto& s = M.set[d.arg]; change(string(s.name), rangeText(s, gRangeShown)); }   // se envia al soltar
        else if (dr == 4) seekTo(gSeekTo);
        else if (dr >= 5) { if (d.arg < (int)M.set.size()) { char b[64]; snprintf(b, sizeof b, "%g,%g", gLimLo, gLimHi); change(string(M.set[d.arg].name), b); } }
        else if (!dr && d.id != NONE && d.id != VSLIDER && d.id != RSLIDER && d.id != RLIMITS && same(d, at(l))) act(d.id, d.arg);
        gDown = {}; refresh(); return 0; }
    case WM_CAPTURECHANGED: gDrag = 0; return 0;
    case WM_MOUSEWHEEL: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)}; ScreenToClient(h, &p); float y = p.y / gScale; int dz = GET_WHEEL_DELTA_WPARAM(w);
        if (gFull && y < H - BAR) { scrollBy(-dz * 0.7f); return 0; }     // sobre la hoja desplaza; sobre la barra, volumen
        static int acc = 0; acc += dz; int n = acc / WHEEL_DELTA; acc %= WHEEL_DELTA; if (n) setVolume(shownVol() + max(-2, min(2, n))); return 0; }
    case WM_KEYDOWN: {
        bool rep = l & (1 << 30), ctrl = GetKeyState(VK_CONTROL) < 0;
        if (w == VK_UP) act(VUP); else if (w == VK_DOWN) act(VDOWN);
        else if (gFull && w == VK_NEXT) scrollBy(400); else if (gFull && w == VK_PRIOR) scrollBy(-400);
        else if (GetKeyState(VK_SHIFT) < 0 && (w == VK_LEFT || w == VK_RIGHT)) seekTo(elapsed() + (w == VK_RIGHT ? 10 : -10));
        else if (rep) return 0;
        else if (gFull && w == VK_BACK) goBack();
        else if (gFull && ctrl && w == 'F') { if (IsWindowVisible(gFind)) SetFocus(gFind); }
        else if (gFull && ctrl && w == VK_TAB) act(TAB, (gTab + (GetKeyState(VK_SHIFT) < 0 ? TABS - 1 : 1)) % TABS);
        else if (w == VK_SPACE) act(PLAY); else if (w == VK_LEFT) act(BACK); else if (w == VK_RIGHT) act(SKIP); else if (w == 'M') act(MUTE); else if (w == 'C' && !ctrl) act(MODE);
        else { int n = w >= '0' && w <= '9' ? (int)w - '0' : w >= VK_NUMPAD0 && w <= VK_NUMPAD9 ? (int)w - VK_NUMPAD0 : -1; auto* d = dirac();
               if (n >= 0 && d) for (auto& o : d->opts) if (o.id == std::to_string(n)) { change("eq-dirac", string(o.id)); break; } }   // 0 = sin Dirac
        return 0; }
    case WM_ACTIVATE: if (LOWORD(w) != WA_INACTIVE && M.online) pollMenu(); return 0;    // por si cambio desde otra app
    case WM_TIMER:
        if (w == 1) { if (gVolShown >= 0 && gDrag != 1 && GetTickCount64() > gVolHold) { gVolShown = -1; refresh(); } if (M.playing() && M.total) refresh(); }
        else if (M.online && !IsIconic(h) && !gDrag) pollMenu();
        return 0;
    case WM_DPICHANGED: { gScale = HIWORD(w) / 96.f; auto* r = (RECT*)l; SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE); layout(); refresh(); return 0; }
    case WM_CLOSE: {
        WINDOWPLACEMENT p{sizeof p}; GetWindowPlacement(h, &p);
        saveCfg(L"x", std::to_wstring(p.rcNormalPosition.left)); saveCfg(L"y", std::to_wstring(p.rcNormalPosition.top)); DestroyWindow(h); return 0; }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
    gp::GdiplusStartupInput gi; ULONG_PTR tok; gp::GdiplusStartup(&tok, &gi, nullptr);
    gLan = WinHttpOpen(L"ControlNode/0.13", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
    gWeb = WinHttpOpen(L"ControlNode/0.13", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    PWSTR ap = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &ap))) { gIni = wstring(ap) + L"\\ControlNode"; CreateDirectoryW(gIni.c_str(), nullptr); gIni += L"\\config.ini"; }
    CoTaskMemFree(ap);
    gTop = loadCfg(L"visible") == L"1";
    WNDCLASSEXW wc{sizeof wc}; wc.style = CS_DBLCLKS; wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"ControlNode";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); wc.hIcon = wc.hIconSm = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    RegisterClassExW(&wc);
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT; wstring sx = loadCfg(L"x"), sy = loadCfg(L"y");
    if (!sx.empty() && !sy.empty()) { POINT p{_wtoi(sx.c_str()) + 60, _wtoi(sy.c_str()) + 20}; if (MonitorFromPoint(p, MONITOR_DEFAULTTONULL)) { x = p.x - 60; y = p.y - 20; } }
    HWND h = CreateWindowExW(gTop ? WS_EX_TOPMOST : 0, L"ControlNode", L"Control Node", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN, x, y, 360, 640, nullptr, nullptr, inst, nullptr);
    if (!h) return 1;
    BOOL dark = TRUE; DwmSetWindowAttribute(h, 20, &dark, sizeof dark);      // barra de titulo oscura
    gWnd = h; gScale = GetDpiForWindow(h) / 96.f;
    gFindBg = CreateSolidBrush(RGB(36, 39, 45));
    gFind = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, h, nullptr, inst, nullptr);
    SendMessageW(gFind, EM_SETCUEBANNER, TRUE, (LPARAM)L"Buscar"); SendMessageW(gFind, EM_LIMITTEXT, 150, 0); SetWindowSubclass(gFind, findProc, 1, 0);
    layout(); gCmd.start(); gArt.start(); gNav.start(); for (auto& t : gThumbs) t.start(); SetTimer(h, 1, 500, nullptr); SetTimer(h, 2, 30000, nullptr);
    ShowWindow(h, show);
    Addr a; if (parseAddr(narrow(loadCfg(L"equipo")), a)) connectTo(a); else search(false);
    MSG msg; while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    ExitProcess(0);                                              // los hilos de red pueden estar esperando
}

