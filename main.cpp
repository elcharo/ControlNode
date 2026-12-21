// Control Node - control remoto minimo para reproductores BluOS, con cambio
// rapido de filtros Dirac Live. Win32 + GDI+ + WinHTTP, sin otras dependencias.
//
// Compilar (MSVC, "x64 Native Tools Command Prompt"):
//   rc app.rc
//   cl /std:c++17 /O2 /EHsc /utf-8 /DUNICODE /D_UNICODE main.cpp app.res /Fe:ControlNode.exe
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
#include <dwmapi.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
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
        const wchar_t* h = json ? L"Content-Type: application/json\r\n" : WINHTTP_NO_ADDITIONAL_HEADERS;
        DWORD n = json ? (DWORD)json->size() : 0;
        if (WinHttpSendRequest(q, h, (DWORD)-1L * (json != nullptr), json ? (void*)json->data() : nullptr, n, n, 0)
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

struct Filter { string id; wstring name; };
struct Model {                       // solo lo toca el hilo de la ventana
    bool online = false, searching = false;
    wstring player, t1, t2, t3, msg;
    string state, streamUrl, image, backUrl, skipUrl;
    int volume = 0, secs = 0, total = 0;
    bool mute = false;
    ULONGLONG secsAt = 0;
    bool diracKnown = false;         // ya se leyo el menu de ajustes
    vector<Filter> filters;          // incluye "Off", tal como lo informa el equipo
    string diracValue, diracPending;
    std::shared_ptr<gp::Bitmap> art;
    bool playing() const { return state == "play" || state == "stream"; }
} M;

static HWND gWnd;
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
} gCmd, gArt;

// Dirac Live no figura en la API publica de BluOS. Es el ajuste "eq-dirac" del menu de audio:
//   leer    GET  /Settings?id=audio&schemaVersion=N    (el equipo redirige al puerto 11001)
//   cambiar POST /alsa_setting   {"eq-dirac":"1"}      (siempre al puerto de control)
struct Dirac { bool read = false; vector<Filter> filters; string value, path = "/alsa_setting"; };

static Dirac readDirac(const Addr& a) {
    Dirac d;
    static std::mutex sm; static Addr sa; static string schema;      // el esquema se pide una vez por equipo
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
    if (!r.ok()) return d;
    d.read = true;
    for (size_t p = 0;;) {
        Elem e = findElem(r.body, "setting", p);
        if (!e.ok()) break;
        p = e.end;
        if (attr(e.tag, "id") != "eq-dirac" && attr(e.tag, "name") != "eq-dirac") continue;
        d.value = attr(e.tag, "value");
        string u = attr(e.tag, "url"), h, path; int port; bool tls;
        if (!u.empty() && u[0] == '/') d.path = u;
        else if (splitUrl(u, h, port, tls, path)) d.path = path;     // del equipo solo se toma la ruta
        for (size_t v = 0;;) {
            Elem o = findElem(e.body, "value", v);
            if (!o.ok()) break;
            v = o.end;
            string id = attr(o.tag, "name"), n = attr(o.tag, "displayName");
            if (!id.empty()) d.filters.push_back({id, widen(n.empty() ? id : n)});
        }
        break;
    }
    return d;
}
static void applyDirac(const Dirac& d) {
    if (!d.read) return;
    bool same = M.diracKnown && M.filters.size() == d.filters.size();
    M.diracKnown = true; M.filters = d.filters; M.diracValue = d.value;
    if (!same) layout();
    refresh();
}
static void pollDirac() {
    int gen = gGen; Addr a = addr();
    if (a.host.empty()) return;
    gCmd.add("dirac-read", [=] { if (gen != gGen) return; Dirac d = readDirac(a); ui(gen, [d] { applyDirac(d); }); });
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
static void setDirac(const string& id) {
    if (!M.online || id == M.diracPending || (M.diracPending.empty() && id == M.diracValue)) return;
    M.diracPending = id; M.msg.clear(); refresh();
    int gen = gGen; Addr a = addr();
    gCmd.add("dirac-set", [=] {
        if (gen != gGen) return;
        Dirac d = readDirac(a);                               // la lista pudo cambiar desde la app de Dirac
        bool exists = std::any_of(d.filters.begin(), d.filters.end(), [&](const Filter& f) { return f.id == id; });
        bool done = false;
        if (exists) {
            string body = "{\"eq-dirac\":" + jsonStr(id) + "}";
            Resp r = request(gLan, a.host, a.port, false, d.path, &body, 8000);
            // Se da por hecho solo cuando el propio equipo informa el valor nuevo.
            for (int i = 0; r.ok() && i < 6 && !done; ++i) {
                if (i) Sleep(400);
                Dirac n = readDirac(a);
                if (n.read) { d = n; done = n.value == id; }
            }
        }
        ui(gen, [=] {
            if (M.diracPending == id) M.diracPending.clear();
            if (!done) M.msg = L"El equipo no confirm\u00f3 el cambio de filtro";
            applyDirac(d); refresh();
        });
    });
}

static void send(const string& path, const string& key = "") {
    int gen = gGen; Addr a = addr();
    gCmd.add(key, [=] {
        if (gen != gGen) return;
        bool ok = get(a, path).ok();
        ui(gen, [ok] { M.msg = ok ? L"" : L"El equipo no respondi\u00f3 al comando"; refresh(); });
    });
}

static void loadArt(const string& image, int gen) {
    Addr a = addr();
    gArt.add("art", [=] {
        string h = a.host, path = image; int port = a.port; bool tls = false; HINTERNET s = gLan;
        if (image.empty()) return;
        if (image[0] == '/') { if (image.compare(0, 8, "/Artwork") == 0) path += (image.find('?') == string::npos ? "?" : "&") + string("followRedirects=1"); }
        else { if (!splitUrl(image, h, port, tls, path)) return; if (h != a.host) s = gWeb; }
        Resp r = request(s, h, port, tls, path, nullptr, 10000);
        std::shared_ptr<gp::Bitmap> out;
        if (r.ok() && !r.body.empty()) {
            IStream* st = SHCreateMemStream((const BYTE*)r.body.data(), (UINT)r.body.size());
            if (st) {
                { gp::Bitmap b(st);
                  if (b.GetLastStatus() == gp::Ok && b.GetWidth() && b.GetHeight()) {   // copia chica, ya decodificada
                      const int N = 480;
                      out = std::make_shared<gp::Bitmap>(N, N, PixelFormat32bppPARGB);
                      gp::Graphics g(out.get());
                      g.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
                      g.SetPixelOffsetMode(gp::PixelOffsetModeHalf);
                      float k = max((float)N / b.GetWidth(), (float)N / b.GetHeight()), w = b.GetWidth() * k, hh = b.GetHeight() * k;
                      g.DrawImage(&b, gp::RectF((N - w) / 2, (N - hh) / 2, w, hh));
                  } }
                st->Release();
            }
        }
        ui(gen, [=] { if (M.image == image) { M.art = out; refresh(); } });
    });
}

static bool gDrag = false; static int gVolShown = -1; static ULONGLONG gVolHold = 0;   // volumen recien pedido

static void applyStatus(const string& x, int gen) {
    M.online = true; M.searching = false;
    M.state = text(x, "state");
    M.t1 = widen(text(x, "title1")); M.t2 = widen(text(x, "title2")); M.t3 = widen(text(x, "title3"));
    if (M.t1.empty()) M.t1 = widen(text(x, "name"));
    M.volume = toInt(text(x, "volume"), 0); M.mute = text(x, "mute") == "1";
    M.secs = toInt(text(x, "secs"), 0); M.total = toInt(text(x, "totlen"), 0); M.secsAt = GetTickCount64();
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
    if (!gDrag && GetTickCount64() > gVolHold) gVolShown = -1;
    string img = text(x, "image");
    if (img != M.image) { M.image = img; M.art.reset(); loadArt(img, gen); }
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
            ui(gen, [x, gen, f] { applyStatus(x, gen); if (f) pollDirac(); });
            // La API pide al menos 1 s entre consultas seguidas (30 s si el equipo no da etag).
            ULONGLONG gap = etag.empty() ? 30000 : 1000, used = GetTickCount64() - t0;
            if (used < gap) Sleep((DWORD)(gap - used));
        } else {
            etag.clear(); first = true;
            ui(gen, [] { M.online = false; M.diracPending.clear(); refresh(); });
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
static wstring gIni; static bool gTop = false;
static void saveCfg(const wchar_t* k, const wstring& v) { WritePrivateProfileStringW(L"app", k, v.c_str(), gIni.c_str()); }
static wstring loadCfg(const wchar_t* k) { wchar_t b[300]; GetPrivateProfileStringW(L"app", k, L"", b, 300, gIni.c_str()); return b; }

static bool parseAddr(string s, Addr& a) {
    s.erase(0, s.find_first_not_of(" \t")); s.erase(s.find_last_not_of(" \t") + 1);
    size_t c = s.find(':');
    a.host = s.substr(0, c); a.port = c == string::npos ? 11000 : atoi(s.c_str() + c + 1);
    return !a.host.empty() && a.port > 0 && a.port < 65536 &&
        std::all_of(a.host.begin(), a.host.end(), [](unsigned char ch) { return (ch < 128 && isalnum(ch)) || ch == '.' || ch == '-'; });
}
static void connectTo(const Addr& a) {
    int gen = ++gGen;
    { std::lock_guard<std::mutex> l(gMx); gAddr = a; }
    M = Model(); M.player = widen(a.host); gDrag = false; gVolShown = -1;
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

enum Id { NONE, PLAYER, PIN, BACK, PLAY, SKIP, MUTE, VDOWN, VUP, SLIDER, DIRAC0 };   // DIRAC0+i = filtro i
struct Btn { int id; gp::RectF r; };
static vector<Btn> gBtns; static int gHot = NONE, gDown = NONE; static float gScale = 1, gH = 0; static const float W = 340;
static float gVolY, gDirY;

static void layout() {
    gBtns.clear();
    auto add = [](int id, float x, float y, float w, float h) { gBtns.push_back({id, gp::RectF(x, y, w, h)}); };
    add(PLAYER, 12, 10, W - 64, 32); add(PIN, W - 44, 10, 32, 32);
    float y = 54 + 200 + 12 + 66 + 24;                         // caratula, tres lineas de texto, progreso
    add(BACK, W / 2 - 92, y + 6, 48, 48); add(PLAY, W / 2 - 30, y, 60, 60); add(SKIP, W / 2 + 44, y + 6, 48, 48);
    gVolY = y + 74;
    add(MUTE, 14, gVolY, 32, 32); add(VDOWN, 50, gVolY, 32, 32); add(SLIDER, 88, gVolY, 158, 32); add(VUP, 252, gVolY, 32, 32);
    gDirY = gVolY + 48;
    float by = gDirY + 28, bw = (W - 32 - 8) / 2;
    int n = (int)M.filters.size();
    for (int i = 0; i < n; ++i) add(DIRAC0 + i, 16 + (i % 2) * (bw + 8), by + (i / 2) * 44.f, bw, 36);
    gH = by + max(1, (n + 1) / 2) * 44.f + 28;
    if (gWnd) {
        RECT rc{0, 0, (LONG)lround(W * gScale), (LONG)lround(gH * gScale)};
        AdjustWindowRectExForDpi(&rc, (DWORD)GetWindowLongPtrW(gWnd, GWL_STYLE), FALSE, 0, (UINT)lround(gScale * 96));
        SetWindowPos(gWnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}
static bool canUse(int id) {
    if (id == PLAYER || id == PIN) return true;
    if (!M.online) return false;
    bool radio = !M.streamUrl.empty();
    if (id == BACK) return !radio || !M.backUrl.empty();
    if (id == SKIP) return !radio || !M.skipUrl.empty();
    if (id == VDOWN || id == VUP || id == SLIDER || id == MUTE) return M.volume >= 0;   // -1 = volumen fijo
    return true;
}
static int shownVol() { return gVolShown >= 0 ? gVolShown : max(0, M.volume); }

static const gp::Color BG(255, 22, 24, 28), CARD(255, 36, 39, 45), HOVER(255, 50, 54, 62), INK(255, 238, 239, 242),
                       DIM(255, 160, 165, 175), OFF(255, 86, 91, 101), ACC(255, 233, 168, 76), ACCINK(255, 34, 24, 8), BAD(255, 240, 140, 120);

static void rounded(gp::GraphicsPath& p, gp::RectF r, float d) {
    p.AddArc(r.X, r.Y, d, d, 180, 90); p.AddArc(r.GetRight() - d, r.Y, d, d, 270, 90);
    p.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0, 90); p.AddArc(r.X, r.GetBottom() - d, d, d, 90, 90); p.CloseFigure();
}
static void box(gp::Graphics& g, gp::RectF r, float radius, gp::Color c) { gp::GraphicsPath p; rounded(p, r, radius * 2); gp::SolidBrush b(c); g.FillPath(&b, &p); }
static void label(gp::Graphics& g, const wstring& s, gp::RectF r, float px, gp::Color c, bool bold = false, gp::StringAlignment al = gp::StringAlignmentCenter) {
    gp::FontFamily seg(L"Segoe UI"); gp::Font f(seg.IsAvailable() ? &seg : gp::FontFamily::GenericSansSerif(), px, bold ? gp::FontStyleBold : gp::FontStyleRegular, gp::UnitPixel);
    gp::StringFormat sf(gp::StringFormatFlagsNoWrap); sf.SetAlignment(al); sf.SetLineAlignment(gp::StringAlignmentCenter); sf.SetTrimming(gp::StringTrimmingEllipsisCharacter);
    gp::SolidBrush b(c); g.DrawString(s.c_str(), -1, &f, r, &sf, &b);
}
static void tri(gp::Graphics& g, float x, float y, float w, float h, gp::Color c) {   // w negativo apunta a la izquierda
    gp::PointF p[3] = {{x, y - h / 2}, {x + w, y}, {x, y + h / 2}}; gp::SolidBrush b(c); g.FillPolygon(&b, p, 3);
}
static wstring clock(int s) { wchar_t b[32]; swprintf(b, 32, L"%d:%02d", s / 60, s % 60); return b; }

static void paint(gp::Graphics& g) {
    g.SetSmoothingMode(gp::SmoothingModeAntiAlias); g.SetTextRenderingHint(gp::TextRenderingHintAntiAliasGridFit);
    g.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
    g.Clear(BG); g.ScaleTransform(gScale, gScale);
    // Caratula y titulos
    gp::RectF ar(W / 2 - 100, 54, 200, 200);
    gp::GraphicsPath ap; rounded(ap, ar, 16);
    if (M.art) { gp::TextureBrush tb(M.art.get()); float k = 200.f / M.art->GetWidth(); tb.TranslateTransform(ar.X, ar.Y); tb.ScaleTransform(k, k); g.FillPath(&tb, &ap); }
    else { gp::SolidBrush b(CARD); g.FillPath(&b, &ap); gp::Pen p(OFF, 3); g.DrawEllipse(&p, W / 2 - 34, 120.f, 68.f, 68.f); g.DrawEllipse(&p, W / 2 - 8, 146.f, 16.f, 16.f); }
    wstring a = M.t1, b = M.t2, c = M.t3;
    if (!M.online) { a = M.searching ? L"Buscando equipos\u2026" : L"Sin conexi\u00f3n"; b = M.searching ? L"" : L"Toc\u00e1 el nombre de arriba para elegir equipo"; c = L""; }
    else if (a.empty()) a = L"Nada en reproducci\u00f3n";
    label(g, a, {16, 264, W - 32, 26}, 17, INK, true); label(g, b, {16, 290, W - 32, 21}, 13.5f, DIM); label(g, c, {16, 310, W - 32, 21}, 13.5f, DIM);
    if (M.online && M.total > 0) {
        int s = M.secs + (M.playing() ? (int)((GetTickCount64() - M.secsAt) / 1000) : 0); s = min(s, M.total);
        box(g, {60, 338, W - 120, 3}, 1.5f, HOVER);
        float w = (W - 120) * s / M.total; if (w > 3) box(g, {60, 338, w, 3}, 1.5f, ACC);
        label(g, clock(s), {8, 330, 48, 18}, 11, DIM); label(g, clock(M.total), {W - 56, 330, 48, 18}, 11, DIM);
    }
    for (auto& k : gBtns) {
        bool en = canUse(k.id), hot = en && gHot == k.id; gp::Color ic = en ? INK : OFF; gp::RectF r = k.r;
        float cx = r.X + r.Width / 2, cy = r.Y + r.Height / 2;
        gp::Pen pen(ic, 2); pen.SetStartCap(gp::LineCapRound); pen.SetEndCap(gp::LineCapRound); gp::SolidBrush br(ic);
        if (hot && k.id != PLAY && k.id != SLIDER && k.id < DIRAC0) box(g, r, 8, HOVER);
        switch (k.id) {
        case PLAYER: {
            gp::SolidBrush d(M.online ? gp::Color(255, 110, 200, 130) : BAD); g.FillEllipse(&d, r.X + 8, cy - 4, 8.f, 8.f);
            label(g, M.player.empty() ? L"Elegir equipo" : M.player, {r.X + 22, r.Y, r.Width - 44, r.Height}, 14, INK, true, gp::StringAlignmentNear);
            gp::Pen v(DIM, 1.8f); float vx = r.GetRight() - 16; g.DrawLine(&v, vx - 4, cy - 2, vx, cy + 2); g.DrawLine(&v, vx, cy + 2, vx + 4, cy - 2); break; }
        case PIN: {                                             // chinche: siempre visible
            gp::Color pc = gTop ? ACC : DIM; gp::SolidBrush pb(pc); gp::Pen pp(pc, 2);
            g.FillRectangle(&pb, cx - 4, cy - 9, 8.f, 9.f); g.DrawLine(&pp, cx - 7, cy + 1, cx + 7, cy + 1); g.DrawLine(&pp, cx, cy + 1, cx, cy + 9); break; }
        case BACK: g.FillRectangle(&br, cx - 10, cy - 9, 3.f, 18.f); tri(g, cx + 9, cy, -16, 18, ic); break;
        case SKIP: g.FillRectangle(&br, cx + 7, cy - 9, 3.f, 18.f); tri(g, cx - 9, cy, 16, 18, ic); break;
        case PLAY: {
            gp::SolidBrush d(!en ? CARD : hot ? gp::Color(255, 245, 188, 104) : ACC); g.FillEllipse(&d, r);
            gp::Color pi = en ? ACCINK : OFF; gp::SolidBrush pb(pi);
            if (M.playing()) { g.FillRectangle(&pb, cx - 9, cy - 11, 6.f, 22.f); g.FillRectangle(&pb, cx + 3, cy - 11, 6.f, 22.f); } else tri(g, cx - 7, cy, 20, 24, pi); break; }
        case MUTE: {
            gp::PointF p[6] = {{cx - 10, cy - 4}, {cx - 6, cy - 4}, {cx, cy - 9}, {cx, cy + 9}, {cx - 6, cy + 4}, {cx - 10, cy + 4}};
            gp::Color mc = en && M.mute ? BAD : ic; gp::SolidBrush mb(mc); gp::Pen mp(mc, 2); g.FillPolygon(&mb, p, 6);
            if (M.mute) { g.DrawLine(&mp, cx + 4, cy - 4, cx + 11, cy + 4); g.DrawLine(&mp, cx + 11, cy - 4, cx + 4, cy + 4); }
            else { g.DrawArc(&mp, cx - 2, cy - 5, 8.f, 10.f, -60.f, 120.f); g.DrawArc(&mp, cx - 3, cy - 9, 14.f, 18.f, -60.f, 120.f); } break; }
        case VUP: g.DrawLine(&pen, cx, cy - 6, cx, cy + 6); [[fallthrough]];
        case VDOWN: g.DrawLine(&pen, cx - 6, cy, cx + 6, cy); break;
        case SLIDER: {
            if (!en) { box(g, {r.X + 7, cy - 2, r.Width - 14, 4}, 2, HOVER); break; }
            float x0 = r.X + 7, w = r.Width - 14, x = x0 + w * shownVol() / 100;
            box(g, {x0, cy - 2, w, 4}, 2, HOVER); if (x - x0 > 4) box(g, {x0, cy - 2, x - x0, 4}, 2, M.mute ? OFF : ACC);
            float q = hot || gDrag ? 8.f : 7.f; gp::SolidBrush kb(INK); g.FillEllipse(&kb, x - q, cy - q, 2 * q, 2 * q); break; }
        default: {
            auto& f = M.filters[k.id - DIRAC0]; bool on = f.id == M.diracValue, pend = f.id == M.diracPending;
            bool lit = on && M.diracPending.empty();
            box(g, r, 8, lit ? ACC : hot ? HOVER : CARD);
            if (pend) { gp::GraphicsPath p; gp::RectF q = r; q.Inflate(-1, -1); rounded(p, q, 14); gp::Pen o(ACC, 2); g.DrawPath(&o, &p); }
            label(g, f.id == "0" ? L"Sin Dirac" : f.name, {r.X + 8, r.Y, r.Width - 16, r.Height}, 13.5f, !en ? OFF : lit ? ACCINK : INK, lit); }
        }
    }
    bool fixed = M.online && M.volume < 0;
    if (M.online) label(g, fixed ? L"fijo" : std::to_wstring(shownVol()), {286, gVolY, 40, 32}, 14, INK, true);
    label(g, L"Dirac Live", {16, gDirY, W - 32, 22}, 12.5f, DIM, true, gp::StringAlignmentNear);
    if (M.filters.empty())
        label(g, !M.online ? L"" : !M.diracKnown ? L"Leyendo filtros\u2026" : L"El equipo no informa filtros guardados", {16, gDirY + 28, W - 32, 36}, 13, DIM, false, gp::StringAlignmentNear);
    label(g, M.msg, {12, gH - 28, W - 24, 22}, 12, BAD);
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
static void chooseMenu(bool afterScan) {
    HMENU m = CreatePopupMenu(); Addr cur = addr();
    for (size_t i = 0; i < gFound.size(); ++i)
        AppendMenuW(m, MF_STRING | (gFound[i].a == cur ? MF_CHECKED : 0), 10 + i, (gFound[i].name + L"  (" + widen(gFound[i].a.host) + L")").c_str());
    if (!gFound.empty()) AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 1, afterScan ? L"Buscar otra vez" : L"Buscar equipos en la red");
    AppendMenuW(m, MF_STRING, 2, L"Escribir la direcci\u00f3n IP\u2026");
    POINT p{(LONG)(12 * gScale), (LONG)(44 * gScale)}; ClientToScreen(gWnd, &p);
    int c = TrackPopupMenu(m, TPM_RETURNCMD, p.x, p.y, 0, gWnd, nullptr); DestroyMenu(m);
    if (c == 1) search(true);
    else if (c == 2) DialogBoxW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_HOST), gWnd, hostDlg);
    else if (c >= 10 && c - 10 < (int)gFound.size()) connectTo(gFound[c - 10].a);
}
static void setVolume(int v) {
    if (!canUse(SLIDER)) return;
    v = min(100, max(0, v)); if (v == shownVol()) return;
    gVolShown = v; gVolHold = GetTickCount64() + 2500; refresh();
    send("/Volume?level=" + std::to_string(v), "vol");
}
static void act(int id) {
    if (!canUse(id)) return;
    switch (id) {
    case PLAYER: chooseMenu(false); break;
    case PIN: gTop = !gTop; saveCfg(L"visible", gTop ? L"1" : L"0"); SetWindowPos(gWnd, gTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE); refresh(); break;
    case BACK: send(M.streamUrl.empty() ? "/Back" : M.backUrl); break;
    case SKIP: send(M.streamUrl.empty() ? "/Skip" : M.skipUrl); break;
    case PLAY: send(M.playing() ? "/Pause" : "/Play"); break;
    case MUTE: send(M.mute ? "/Volume?mute=0" : "/Volume?mute=1"); break;
    case VDOWN: setVolume(shownVol() - 2); break;
    case VUP: setVolume(shownVol() + 2); break;
    default: if (id >= DIRAC0 && id - DIRAC0 < (int)M.filters.size()) setDirac(M.filters[id - DIRAC0].id);
    }
}
static int hit(LPARAM l) { float x = GET_X_LPARAM(l) / gScale, y = GET_Y_LPARAM(l) / gScale; for (auto& b : gBtns) if (b.r.Contains(x, y)) return b.id; return NONE; }
static gp::RectF rectOf(int id) { for (auto& b : gBtns) if (b.id == id) return b.r; return {}; }
static int gGrab = 0;                                            // distancia entre el cursor y la perilla

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CALL: { std::unique_ptr<std::function<void()>> f((std::function<void()>*)l); (*f)(); return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r);
        if (r.right > 0 && r.bottom > 0) { gp::Bitmap b(r.right, r.bottom, PixelFormat32bppPARGB); { gp::Graphics g(&b); paint(g); } gp::Graphics s(dc); s.DrawImage(&b, 0, 0, r.right, r.bottom); }
        EndPaint(h, &ps); return 0; }
    case WM_MOUSEMOVE: {
        if (gDrag) { auto r = rectOf(SLIDER); setVolume((int)lround(((GET_X_LPARAM(l) - gGrab) / gScale - r.X - 7) * 100 / (r.Width - 14))); return 0; }
        int id = hit(l); if (id != gHot) { gHot = id; refresh(); TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0}; TrackMouseEvent(&t); } return 0; }
    case WM_MOUSELEAVE: gHot = NONE; refresh(); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        gDown = hit(l); SetCapture(h);
        if (gDown == SLIDER && canUse(SLIDER)) {
            // Solo se arrastra desde la perilla. Un clic suelto en la barra mueve 2 puntos:
            // asi un clic errado no manda el volumen al maximo.
            auto r = rectOf(SLIDER); int k = (int)((r.X + 7 + (r.Width - 14) * shownVol() / 100) * gScale), x = GET_X_LPARAM(l);
            if (abs(x - k) <= 12 * gScale) { gDrag = true; gGrab = x - k; } else setVolume(shownVol() + (x > k ? 2 : -2));
            gDown = NONE;
        } return 0;
    case WM_LBUTTONUP: { int d = gDown; gDown = NONE; gDrag = false; ReleaseCapture(); if (d != NONE && d == hit(l)) act(d); refresh(); return 0; }
    case WM_CAPTURECHANGED: gDrag = false; return 0;
    case WM_MOUSEWHEEL: { static int acc = 0; acc += GET_WHEEL_DELTA_WPARAM(w); int n = acc / WHEEL_DELTA; acc %= WHEEL_DELTA; if (n) setVolume(shownVol() + max(-2, min(2, n))); return 0; }
    case WM_KEYDOWN: {
        bool rep = l & (1 << 30);
        if (w == VK_UP) act(VUP); else if (w == VK_DOWN) act(VDOWN);
        else if (rep) return 0;
        else if (w == VK_SPACE) act(PLAY); else if (w == VK_LEFT) act(BACK); else if (w == VK_RIGHT) act(SKIP); else if (w == 'M') act(MUTE);
        else { int n = w >= '0' && w <= '9' ? (int)w - '0' : w >= VK_NUMPAD0 && w <= VK_NUMPAD9 ? (int)w - VK_NUMPAD0 : -1;
               if (n >= 0) for (auto& f : M.filters) if (f.id == std::to_string(n)) { setDirac(f.id); break; } }   // 0 = sin Dirac
        return 0; }
    case WM_ACTIVATE: if (LOWORD(w) != WA_INACTIVE && M.online) pollDirac(); return 0;   // por si cambio desde otra app
    case WM_TIMER:
        if (w == 1) { if (gVolShown >= 0 && !gDrag && GetTickCount64() > gVolHold) { gVolShown = -1; refresh(); } if (M.playing() && M.total) refresh(); }
        else if (M.online && !IsIconic(h)) pollDirac();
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
    gLan = WinHttpOpen(L"ControlNode/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
    gWeb = WinHttpOpen(L"ControlNode/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    PWSTR ap = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &ap))) { gIni = wstring(ap) + L"\\ControlNode"; CreateDirectoryW(gIni.c_str(), nullptr); gIni += L"\\config.ini"; }
    CoTaskMemFree(ap);
    gTop = loadCfg(L"visible") == L"1";
    WNDCLASSEXW wc{sizeof wc}; wc.style = CS_DBLCLKS; wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"ControlNode";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); wc.hIcon = wc.hIconSm = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    RegisterClassExW(&wc);
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT; wstring sx = loadCfg(L"x"), sy = loadCfg(L"y");
    if (!sx.empty() && !sy.empty()) { POINT p{_wtoi(sx.c_str()) + 60, _wtoi(sy.c_str()) + 20}; if (MonitorFromPoint(p, MONITOR_DEFAULTTONULL)) { x = p.x - 60; y = p.y - 20; } }
    HWND h = CreateWindowExW(gTop ? WS_EX_TOPMOST : 0, L"ControlNode", L"Control Node", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, x, y, 360, 640, nullptr, nullptr, inst, nullptr);
    if (!h) return 1;
    BOOL dark = TRUE; DwmSetWindowAttribute(h, 20, &dark, sizeof dark);      // barra de titulo oscura
    gWnd = h; gScale = GetDpiForWindow(h) / 96.f;
    layout(); gCmd.start(); gArt.start(); SetTimer(h, 1, 500, nullptr); SetTimer(h, 2, 30000, nullptr);
    ShowWindow(h, show);
    Addr a; if (parseAddr(narrow(loadCfg(L"equipo")), a)) connectTo(a); else search(false);
    MSG msg; while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    ExitProcess(0);                                              // los hilos de red pueden estar esperando
}
