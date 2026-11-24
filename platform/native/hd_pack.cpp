/* hd_pack.cpp - the HD art pack's download (see hd_pack.h). One worker thread; the menu polls the phase. */
#include "hd_pack.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#elif defined(__ANDROID__)
#include <SDL.h>
#include <jni.h>
#endif

namespace fs = std::filesystem;

namespace {

struct Part { std::string name, file, sha; long long bytes = 0; };

std::atomic<int> s_phase{HDP_IDLE};
std::atomic<bool> s_stop{false};
std::atomic<long long> s_need{0}, s_done{0};
std::string s_dir, s_err, s_cur;   /* s_cur: the file being written (its size is the progress) */
std::mutex s_mu;
std::vector<Part> s_todo;
std::map<std::string, std::string> s_state;   /* installed part -> its sha256 */
bool s_has_pack = false;
std::thread s_thread;

#if defined(__ANDROID__)
const char *k_platform = "mobile";
jclass s_dl_class = nullptr;   /* org.libsdl.app.HdDownload, found on the main thread (a native thread can't) */
#else
const char *k_platform = "pc";
#endif

fs::path P(const std::string &s) { return fs::u8path(s); }

/* ---------------- SHA-256 ---------------- */
struct Sha256 {
    uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    uint8_t buf[64]; size_t n = 0; uint64_t len = 0;
    static uint32_t r(uint32_t x, int k) { return (x >> k) | (x << (32 - k)); }
    void block(const uint8_t *p) {
        static const uint32_t K[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,
            0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,
            0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
            0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,
            0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
            0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i*4] << 24 | (uint32_t)p[i*4+1] << 16 | (uint32_t)p[i*4+2] << 8 | p[i*4+3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = r(w[i-15], 7) ^ r(w[i-15], 18) ^ (w[i-15] >> 3), s1 = r(w[i-2], 17) ^ r(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = hh + (r(e, 6) ^ r(e, 11) ^ r(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
            uint32_t t2 = (r(a, 2) ^ r(a, 13) ^ r(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    void add(const uint8_t *p, size_t k) {
        len += k;
        while (k) {
            size_t t = std::min(k, 64 - n);
            memcpy(buf + n, p, t); n += t; p += t; k -= t;
            if (n == 64) { block(buf); n = 0; }
        }
    }
    std::string hex() {
        uint64_t bits = len * 8;
        uint8_t pad = 0x80; add(&pad, 1);
        uint8_t z = 0; while (n != 56) add(&z, 1);
        uint8_t L[8]; for (int i = 0; i < 8; i++) L[i] = (uint8_t)(bits >> (56 - 8 * i));
        add(L, 8);
        char o[65];
        for (int i = 0; i < 8; i++) snprintf(o + i * 8, 9, "%08x", h[i]);
        return o;
    }
};

std::string sha256_file(const std::string &path)
{
    std::ifstream f(P(path), std::ios::binary);
    if (!f) return "";
    Sha256 s;
    std::vector<char> b(1 << 20);
    while (f) { f.read(b.data(), (std::streamsize)b.size()); s.add((const uint8_t *)b.data(), (size_t)f.gcount()); }
    return s.hex();
}

/* ---------------- HTTP: url -> file, appended from `offset` (a resumed download) ---------------- */
#if defined(_WIN32)
std::wstring W(const std::string &s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n ? n - 1 : 0, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

int http_get(const std::string &url, const std::string &path, long long offset)
{
    std::wstring wu = W(url);
    URL_COMPONENTS uc = {}; uc.dwStructSize = sizeof uc;
    wchar_t host[256], upath[2048];
    uc.lpszHostName = host; uc.dwHostNameLength = 256; uc.lpszUrlPath = upath; uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(wu.c_str(), 0, 0, &uc)) return -1;
    HINTERNET ses = WinHttpOpen(L"XMen2Remastered/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return -1;
    WinHttpSetTimeouts(ses, 15000, 15000, 30000, 60000);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", upath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    int rc = -1;
    if (req) {
        std::wstring hdr;
        if (offset > 0) hdr = L"Range: bytes=" + std::to_wstring(offset) + L"-\r\n";
        if (WinHttpSendRequest(req, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(), (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
            && WinHttpReceiveResponse(req, nullptr)) {
            DWORD code = 0, sz = sizeof code;
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX);
            if (code == 200 || code == 206) {
                FILE *f = _wfopen(P(path).wstring().c_str(), code == 206 ? L"ab" : L"wb");   /* 200: the server sent it all again */
                if (f) {
                    std::vector<char> b(1 << 16);
                    DWORD got = 0;
                    rc = 0;
                    while (!s_stop) {
                        if (!WinHttpReadData(req, b.data(), (DWORD)b.size(), &got)) { rc = -2; break; }
                        if (!got) break;
                        if (fwrite(b.data(), 1, got, f) != got) { rc = -3; break; }
                    }
                    if (s_stop) rc = -4;
                    fclose(f);
                }
            } else if (code == 416) rc = 0;   /* nothing left to send: the file is complete */
            else rc = (int)code;
        }
        WinHttpCloseHandle(req);
    }
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return rc;
}
#elif defined(__ANDROID__)
int http_get(const std::string &url, const std::string &path, long long offset)
{
    JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();   /* attaches this thread */
    if (!env || !s_dl_class) return -1;
    jmethodID m = env->GetStaticMethodID(s_dl_class, "get", "(Ljava/lang/String;Ljava/lang/String;J)I");
    if (!m) { env->ExceptionClear(); return -1; }
    jstring ju = env->NewStringUTF(url.c_str()), jp = env->NewStringUTF(path.c_str());
    jint rc = env->CallStaticIntMethod(s_dl_class, m, ju, jp, (jlong)offset);
    if (env->ExceptionCheck()) { env->ExceptionClear(); rc = -1; }
    env->DeleteLocalRef(ju); env->DeleteLocalRef(jp);
    return rc;
}
#else
int http_get(const std::string &url, const std::string &path, long long offset)
{
    std::string cmd = "curl -fsSL " + std::string(offset > 0 ? "-C - " : "") + "-o '" + path + "' '" + url + "'";
    return system(cmd.c_str()) == 0 ? 0 : -1;
}
#endif

long long file_size(const std::string &p) { std::error_code ec; auto s = fs::file_size(P(p), ec); return ec ? -1 : (long long)s; }

/* ---------------- the manifest (our own small JSON: no nesting inside a part) ---------------- */
std::string field(const std::string &obj, const char *key)
{
    std::string k = std::string("\"") + key + "\"";
    size_t i = obj.find(k);
    if (i == std::string::npos) return "";
    i = obj.find(':', i + k.size());
    if (i == std::string::npos) return "";
    i = obj.find_first_not_of(" \t\r\n", i + 1);
    if (i == std::string::npos) return "";
    if (obj[i] == '"') { size_t e = obj.find('"', i + 1); return obj.substr(i + 1, e - i - 1); }
    size_t e = obj.find_first_of(",}\r\n", i);
    return obj.substr(i, e - i);
}

std::vector<Part> parse_manifest(const std::string &js)
{
    std::vector<Part> v;
    size_t i = js.find("\"parts\"");
    if (i == std::string::npos) return v;
    while ((i = js.find('{', i)) != std::string::npos) {
        size_t e = js.find('}', i);
        if (e == std::string::npos) break;
        std::string o = js.substr(i, e - i + 1);
        std::string plat = field(o, "platform");
        if (plat == "all" || plat == k_platform) {
            Part p; p.name = field(o, "name"); p.file = field(o, "file"); p.sha = field(o, "sha256");
            p.bytes = atoll(field(o, "bytes").c_str());
            if (!p.name.empty() && !p.file.empty() && p.sha.size() == 64) v.push_back(p);
        }
        i = e + 1;
    }
    return v;
}

void load_state()
{
    s_state.clear();
    std::ifstream f(P(s_dir + "/.pack_state"));
    std::string n, h;
    while (f >> n >> h) s_state[n] = h;
}

void save_state()
{
    std::ofstream f(P(s_dir + "/.pack_state"), std::ios::trunc);
    for (auto &kv : s_state) f << kv.first << ' ' << kv.second << '\n';
}

/* ---------------- a stored ZIP (method 0, no ZIP64): every file into s_dir ---------------- */
uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

bool extract(const std::string &zip, bool replace_dirs)
{
    std::ifstream f(P(zip), std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    long long size = f.tellg();
    long long tail = std::min<long long>(size, 65557);
    std::vector<uint8_t> t((size_t)tail);
    f.seekg(size - tail); f.read((char *)t.data(), tail);
    long long eocd = -1;
    for (long long i = tail - 22; i >= 0; i--) if (le32(&t[(size_t)i]) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) return false;
    uint32_t cd_size = le32(&t[(size_t)eocd + 12]), cd_off = le32(&t[(size_t)eocd + 16]);
    std::vector<uint8_t> cd(cd_size);
    f.seekg(cd_off); f.read((char *)cd.data(), cd_size);
    struct E { std::string name; uint32_t off, csize; uint16_t method; };
    std::vector<E> es;
    for (size_t p = 0; p + 46 <= cd.size() && le32(&cd[p]) == 0x02014b50;) {
        E e; e.method = le16(&cd[p + 10]); e.csize = le32(&cd[p + 20]);
        uint16_t nl = le16(&cd[p + 28]), xl = le16(&cd[p + 30]), cl = le16(&cd[p + 32]);
        e.off = le32(&cd[p + 42]);
        e.name.assign((const char *)&cd[p + 46], nl);
        es.push_back(e);
        p += 46 + nl + xl + cl;
    }
    if (replace_dirs) {   /* a stage part: its folders are replaced whole (no stale files of an older version) */
        std::set<std::string> tops;
        for (auto &e : es) {
            size_t a = e.name.find('/'), b = a == std::string::npos ? a : e.name.find('/', a + 1);
            if (b != std::string::npos) tops.insert(e.name.substr(0, b));
        }
        for (auto &d : tops) { std::error_code ec; fs::remove_all(P(s_dir + "/" + d), ec); }
    }
    std::vector<char> b(1 << 20);
    for (auto &e : es) {
        if (e.name.empty() || e.name.back() == '/') continue;
        if (e.method != 0 || e.name.find("..") != std::string::npos || e.name[0] == '/') return false;
        uint8_t lh[30];
        f.seekg(e.off); f.read((char *)lh, 30);
        if (le32(lh) != 0x04034b50) return false;
        f.seekg((long long)e.off + 30 + le16(lh + 26) + le16(lh + 28));
        fs::path out = P(s_dir + "/" + e.name);
        std::error_code ec; fs::create_directories(out.parent_path(), ec);
        std::ofstream o(out, std::ios::binary | std::ios::trunc);
        if (!o) return false;
        for (uint32_t left = e.csize; left;) {
            uint32_t k = std::min<uint32_t>(left, (uint32_t)b.size());
            f.read(b.data(), k);
            if ((uint32_t)f.gcount() != k) return false;
            o.write(b.data(), k); left -= k;
        }
        if (s_stop) return false;
    }
    return true;
}

/* the release's folder: HDPACK_URL, or XMEN2_PACK_URL (a test server) */
std::string base_url() { const char *e = getenv("XMEN2_PACK_URL"); return e && *e ? e : HDPACK_URL; }

void fail(const std::string &why) { { std::lock_guard<std::mutex> l(s_mu); s_err = why; } fprintf(stderr, "[hdpack] %s\n", why.c_str()); s_phase = HDP_FAILED; }

std::string s_app_tag, s_app_url;
std::atomic<bool> s_app_new{false};

std::vector<int> version_of(const std::string &t)
{
    std::vector<int> v; int n = -1;
    for (char c : t) {
        if (c >= '0' && c <= '9') n = (n < 0 ? 0 : n * 10) + (c - '0');
        else if (n >= 0) { v.push_back(n); n = -1; }
    }
    if (n >= 0) v.push_back(n);
    return v;
}

void check_app_update(const std::string &dl)
{
    std::string p = dl + "/app_release.json";
    std::error_code ec; fs::remove(P(p), ec);
    if (http_get(XMEN2_RELEASES_API, p, 0) != 0) return;
    std::ifstream f(P(p), std::ios::binary);
    std::string js((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::string tag = field(js, "tag_name"), url = field(js, "html_url");
    if (tag.empty() || url.empty()) return;
    const char *cur = getenv("XMEN2_VERSION_TEST");   /* testing the notice: pretend to be this version */
    if (!cur || !*cur) cur = XMEN2_REMASTER_VERSION;
    if (version_of(tag) > version_of(cur)) {
        { std::lock_guard<std::mutex> l(s_mu); s_app_tag = tag; s_app_url = url; }
        s_app_new = true;
        fprintf(stderr, "[hdpack] a newer release: %s (this is %s)\n", tag.c_str(), cur);
    }
}

void check_worker()
{
    std::error_code ec;
    fs::create_directories(P(s_dir + "/.dl"), ec);
    check_app_update(s_dir + "/.dl");
    std::string mpath = s_dir + "/.dl/manifest.json";
    fs::remove(P(mpath), ec);
    int rc = http_get(base_url() + "manifest.json", mpath, 0);
    std::ifstream f(P(mpath), std::ios::binary);
    std::string js((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<Part> parts = rc == 0 ? parse_manifest(js) : std::vector<Part>();
    if (parts.empty()) { fprintf(stderr, "[hdpack] no manifest (%d): playing with what is there\n", rc); s_phase = HDP_OFFLINE; return; }
    load_state();
    s_has_pack = fs::exists(P(s_dir + "/index.tsv"), ec);
    std::vector<Part> todo;
    long long need = 0;
    for (auto &p : parts) {
        auto it = s_state.find(p.name);
        if (it == s_state.end() || it->second != p.sha) { todo.push_back(p); need += p.bytes; }
    }
    { std::lock_guard<std::mutex> l(s_mu); s_todo = todo; }
    s_need = need;
    fprintf(stderr, "[hdpack] %zu parts, %zu to download (%lld MB)\n", parts.size(), todo.size(), need >> 20);
    s_phase = todo.empty() ? HDP_CURRENT : HDP_OFFER;
}

void download_worker()
{
    std::vector<Part> todo;
    { std::lock_guard<std::mutex> l(s_mu); todo = s_todo; s_err.clear(); }
    s_done = 0;
    for (auto &p : todo) {
        std::string tmp = s_dir + "/.dl/" + p.file;
        { std::lock_guard<std::mutex> l(s_mu); s_cur = tmp; }
        long long have = file_size(tmp);
        if (have > p.bytes) { std::error_code ec; fs::remove(P(tmp), ec); have = -1; }
        if (have < p.bytes) {
            int rc = http_get(base_url() + p.file, tmp, have > 0 ? have : 0);
            if (s_stop) { s_phase = HDP_OFFER; return; }
            if (rc != 0) { fail("download " + p.file + " (" + std::to_string(rc) + ")"); return; }
        }
        if (sha256_file(tmp) != p.sha) { std::error_code ec; fs::remove(P(tmp), ec); fail("checksum " + p.file); return; }
        if (!extract(tmp, p.name != "core")) { if (s_stop) { s_phase = HDP_OFFER; return; } fail("extract " + p.file); return; }
        { std::error_code ec; fs::remove(P(tmp), ec); }
        s_state[p.name] = p.sha;
        save_state();
        s_done += p.bytes;
        { std::lock_guard<std::mutex> l(s_mu); s_cur.clear(); }
        fprintf(stderr, "[hdpack] %s installed\n", p.name.c_str());
    }
    s_phase = HDP_DONE;
}

void join() { if (s_thread.joinable()) s_thread.join(); }

}   // namespace

void hdpack_check(const std::string &dir)
{
    if (s_phase != HDP_IDLE) return;
    s_dir = dir;
#if defined(__ANDROID__)
    if (!s_dl_class) {
        JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
        jclass c = env ? env->FindClass("org/libsdl/app/HdDownload") : nullptr;
        if (c) { s_dl_class = (jclass)env->NewGlobalRef(c); env->DeleteLocalRef(c); }
        else if (env) env->ExceptionClear();
    }
#endif
    s_phase = HDP_CHECKING;
    s_thread = std::thread(check_worker);
}

int hdpack_phase(void)
{
    int p = s_phase;
    if (p != HDP_CHECKING && p != HDP_DOWNLOADING) join();
    return p;
}

long long hdpack_need_bytes(void) { return s_need; }
bool hdpack_has_pack(void) { return s_has_pack; }
const char *hdpack_error(void) { return s_err.c_str(); }
void hdpack_skip(void) { if (s_phase == HDP_OFFER || s_phase == HDP_FAILED) s_phase = HDP_CURRENT; }

void hdpack_download(void)
{
    if (s_phase != HDP_OFFER && s_phase != HDP_FAILED) return;
    join();
    s_stop = false;
    s_phase = HDP_DOWNLOADING;
    s_thread = std::thread(download_worker);
}

void hdpack_cancel(void)
{
    if (s_phase != HDP_DOWNLOADING) return;
    s_stop = true;
    join();
    s_stop = false;
}

float hdpack_progress(void)
{
    long long need = s_need;
    if (need <= 0) return 1.0f;
    std::string cur;
    { std::lock_guard<std::mutex> l(s_mu); cur = s_cur; }
    long long part = cur.empty() ? 0 : std::max(0LL, file_size(cur));
    return (float)std::min(1.0, (double)(s_done + part) / (double)need);
}

const char *hdpack_app_update(void) { return s_app_new ? s_app_tag.c_str() : nullptr; }
const char *hdpack_app_url(void) { return s_app_url.c_str(); }
void hdpack_app_dismiss(void) { s_app_new = false; }
