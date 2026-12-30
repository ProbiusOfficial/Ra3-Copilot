// updater.cpp - 启动器自更新
//
// 流程：拉取 update.txt 清单 → 若远端版本更新：优先选与当前 exe 的 sha256 匹配的
// 差分补丁（zstd 前缀字典），没有匹配补丁就下完整 exe → 校验 → 落 <exe>.new
// 并写运行目录 update_pending.txt → 当下一次退出/启动时把 <exe>.new 换到 <exe>。
//
// 清单（update.txt，key=value）：
//   version=1.5.2
//   exe_name=Ra3Copilot-v1.5.2-win-x86.exe
//   exe_size=2363904
//   exe_sha256=<64 hex>
//   delta.0.from_version=1.5.1
//   delta.0.from_sha256=<64 hex>
//   delta.0.patch=Ra3Copilot-v1.5.2-from-1.5.1.exepatch
//   delta.0.patch_size=30584
//   delta.0.patch_sha256=<64 hex>
// 地址默认取 GitHub 最新 Release 的 assets；可用环境变量 RA3COPILOT_UPDATE_URL 覆盖（镜像/局域网调试）。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include "updater.h"

#pragma comment(lib, "winhttp.lib")

// zstddeclib.c（third_party/zstd，单文件解码器）里的 C 符号
extern "C" {
struct ZSTD_DCtx_s;
typedef struct ZSTD_DCtx_s ZSTD_DCtx;
ZSTD_DCtx* ZSTD_createDCtx(void);
size_t ZSTD_freeDCtx(ZSTD_DCtx*);
size_t ZSTD_decompress_usingDict(ZSTD_DCtx*, void*, size_t, const void*, size_t, const void*, size_t);
unsigned ZSTD_isError(size_t);
}

namespace upd {
namespace {

const wchar_t* kDefaultManifestUrl =
    L"https://github.com/ProbiusOfficial/Ra3-Copilot/releases/latest/download/update.txt";

// ===================== 基础工具 =====================

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring w(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

std::string LowerAscii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::wstring Join(const std::wstring& a, const std::wstring& b) {
    std::wstring r = a;
    if (!r.empty() && r.back() != L'\\' && r.back() != L'/') r += L'\\';
    r += b;
    return r;
}

bool FileExists(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring ManifestUrl() {
    wchar_t buf[1024] = { 0 };
    const DWORD n = GetEnvironmentVariableW(L"RA3COPILOT_UPDATE_URL", buf, 1024);
    if (n > 0 && n < 1024) return std::wstring(buf, n);
    return kDefaultManifestUrl;
}

std::wstring SizeText(unsigned long long n) {
    wchar_t b[64];
    if (n >= 1024ULL * 1024ULL)
        _snwprintf_s(b, _TRUNCATE, L"%.1f MB", static_cast<double>(n) / (1024.0 * 1024.0));
    else if (n >= 1024ULL)
        _snwprintf_s(b, _TRUNCATE, L"%.1f KB", static_cast<double>(n) / 1024.0);
    else
        _snwprintf_s(b, _TRUNCATE, L"%llu B", n);
    return b;
}

bool ReadAll(const std::wstring& path, std::vector<unsigned char>& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > (512LL << 20)) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    size_t off = 0;
    bool ok = true;
    while (off < out.size()) {
        const DWORD want = static_cast<DWORD>(std::min<size_t>(out.size() - off, 1u << 20));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + off, want, &got, nullptr) || got == 0) { ok = false; break; }
        off += got;
    }
    CloseHandle(h);
    if (!ok) out.clear();
    return ok;
}

bool WriteAll(const std::wstring& path, const void* data, size_t len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const unsigned char* p = static_cast<const unsigned char*>(data);
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        const DWORD want = static_cast<DWORD>(std::min<size_t>(len - off, 1u << 20));
        DWORD wrote = 0;
        if (!WriteFile(h, p + off, want, &wrote, nullptr) || wrote == 0) { ok = false; break; }
        off += wrote;
    }
    CloseHandle(h);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

// ===================== SHA-256 =====================

inline uint32_t Rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

struct Sha256 {
    uint32_t h[8];
    uint64_t total = 0;
    unsigned char buf[64];
    size_t used = 0;

    void Init() {
        h[0] = 0x6a09e667u; h[1] = 0xbb67ae85u; h[2] = 0x3c6ef372u; h[3] = 0xa54ff53au;
        h[4] = 0x510e527fu; h[5] = 0x9b05688cu; h[6] = 0x1f83d9abu; h[7] = 0x5be0cd19u;
        total = 0;
        used = 0;
    }

    void Block(const unsigned char* p) {
        static const uint32_t K[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (static_cast<uint32_t>(p[i * 4]) << 24) | (static_cast<uint32_t>(p[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(p[i * 4 + 2]) << 8) | p[i * 4 + 3];
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            const uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    void Update(const void* data, size_t len) {
        const unsigned char* p = static_cast<const unsigned char*>(data);
        total += len;
        while (len) {
            if (used == 0 && len >= 64) { Block(p); p += 64; len -= 64; continue; }
            const size_t take = std::min<size_t>(len, 64 - used);
            memcpy(buf + used, p, take);
            used += take; p += take; len -= take;
            if (used == 64) { Block(buf); used = 0; }
        }
    }

    void Final(unsigned char out[32]) {
        const uint64_t bits = total * 8;
        const unsigned char pad = 0x80;
        Update(&pad, 1);
        const unsigned char zero = 0;
        while (used != 56) Update(&zero, 1);
        unsigned char lenb[8];
        for (int i = 0; i < 8; ++i) lenb[7 - i] = static_cast<unsigned char>(bits >> (i * 8));
        Update(lenb, 8);
        for (int i = 0; i < 8; ++i) {
            out[i * 4] = static_cast<unsigned char>(h[i] >> 24);
            out[i * 4 + 1] = static_cast<unsigned char>(h[i] >> 16);
            out[i * 4 + 2] = static_cast<unsigned char>(h[i] >> 8);
            out[i * 4 + 3] = static_cast<unsigned char>(h[i]);
        }
    }
};

std::wstring Sha256Hex(const void* data, size_t len) {
    Sha256 s;
    s.Init();
    s.Update(data, len);
    unsigned char d[32];
    s.Final(d);
    static const wchar_t* kHex = L"0123456789abcdef";
    std::wstring out(64, L'0');
    for (int i = 0; i < 32; ++i) {
        out[i * 2] = kHex[d[i] >> 4];
        out[i * 2 + 1] = kHex[d[i] & 0xf];
    }
    return out;
}

bool IsHex64(const std::wstring& s) {
    if (s.size() != 64) return false;
    for (wchar_t c : s)
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return false;
    return true;
}

// ===================== 版本比较 =====================

int CmpVersion(const std::wstring& a, const std::wstring& b) {
    size_t ia = 0, ib = 0;
    for (int part = 0; part < 4; ++part) {
        unsigned long x = 0, y = 0;
        while (ia < a.size() && a[ia] != L'.') {
            if (a[ia] >= L'0' && a[ia] <= L'9') x = x * 10 + static_cast<unsigned long>(a[ia] - L'0');
            ++ia;
        }
        while (ib < b.size() && b[ib] != L'.') {
            if (b[ib] >= L'0' && b[ib] <= L'9') y = y * 10 + static_cast<unsigned long>(b[ib] - L'0');
            ++ib;
        }
        if (x != y) return x < y ? -1 : 1;
        if (ia < a.size()) ++ia;
        if (ib < b.size()) ++ib;
    }
    return 0;
}

// ===================== HTTP =====================

std::wstring WinErrText(DWORD e) {
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring s = buf ? buf : L"";
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ' || s.back() == L'.'))
        s.pop_back();
    return s;
}

std::wstring NetErr(const wchar_t* what) {
    const DWORD e = GetLastError();
    std::wstring t = WinErrText(e);
    if (t.empty()) t = L"错误 " + std::to_wstring(e);
    return std::wstring(what) + L"（" + t + L"）";
}

struct Url {
    bool https = false;
    std::wstring host;
    unsigned short port = 0;
    std::wstring path;
};

bool ParseUrl(const std::wstring& url, Url& out) {
    if (url.compare(0, 8, L"https://") == 0) { out.https = true; out.port = 443; }
    else if (url.compare(0, 7, L"http://") == 0) { out.https = false; out.port = 80; }
    else return false;
    const size_t s = out.https ? 8 : 7;
    const size_t e = url.find_first_of(L"/?#", s);
    const std::wstring hostport = url.substr(s, e == std::wstring::npos ? std::wstring::npos : e - s);
    if (hostport.empty()) return false;
    const size_t colon = hostport.rfind(L':');
    if (colon != std::wstring::npos && hostport.find(L']') == std::wstring::npos) {
        out.host = hostport.substr(0, colon);
        out.port = static_cast<unsigned short>(wcstoul(hostport.c_str() + colon + 1, nullptr, 10));
    } else {
        out.host = hostport;
    }
    out.path = (e == std::wstring::npos) ? L"/" : url.substr(e);
    return !out.host.empty() && out.port != 0;
}

// GET 到内存（单次）；最多 6 次跳转（GitHub Release 资产会 302 到 objects.githubusercontent.com）
bool HttpFetchOnce(const std::wstring& url, size_t maxBytes, std::vector<unsigned char>& out,
                   std::wstring& err, bool& netFail) {
    out.clear();
    err.clear();
    netFail = false;
    HINTERNET session = WinHttpOpen(L"Ra3Copilot-Updater/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { err = NetErr(L"初始化网络失败"); netFail = true; return false; }
    WinHttpSetTimeouts(session, 6000, 8000, 15000, 30000);

    std::wstring cur = url;
    for (int hop = 0; hop < 6; ++hop) {
        Url u;
        if (!ParseUrl(cur, u)) { err = L"更新地址格式无效"; break; }

        HINTERNET conn = WinHttpConnect(session, u.host.c_str(), u.port, 0);
        if (!conn) { err = NetErr(L"连接更新服务器失败"); netFail = true; break; }
        HINTERNET req = WinHttpOpenRequest(conn, L"GET", u.path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           u.https ? WINHTTP_FLAG_SECURE : 0);
        if (!req) { err = NetErr(L"创建请求失败"); WinHttpCloseHandle(conn); netFail = true; break; }
        WinHttpAddRequestHeaders(req, L"User-Agent: Ra3Copilot-Updater/1.0\r\n", static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

        const BOOL sent = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
                          WinHttpReceiveResponse(req, nullptr);
        if (!sent) {
            err = NetErr(L"请求更新失败");
            netFail = true;
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            break;
        }

        DWORD status = 0, slen = sizeof(status);
        if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen, WINHTTP_NO_HEADER_INDEX)) {
            err = NetErr(L"读取响应状态失败");
            netFail = true;
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            break;
        }

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            wchar_t loc[2048] = { 0 };
            DWORD llen = sizeof(loc) - sizeof(wchar_t);
            const BOOL gotLoc = WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                                    loc, &llen, WINHTTP_NO_HEADER_INDEX);
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            if (!gotLoc) { err = L"跳转响应缺少地址"; break; }
            loc[2047] = 0;
            const std::wstring L(loc);
            if (L.rfind(L"http://", 0) == 0 || L.rfind(L"https://", 0) == 0) {
                cur = L;
            } else {
                std::wstring base = u.https ? L"https://" : L"http://";
                base += u.host;
                if ((u.https && u.port != 443) || (!u.https && u.port != 80))
                    base += L":" + std::to_wstring(u.port);
                cur = base + ((L.empty() || L[0] != L'/') ? L"/" + L : L);
            }
            continue;
        }

        if (status != 200) {
            err = L"更新服务器返回 HTTP " + std::to_wstring(status);
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            break;
        }

        std::vector<unsigned char> body;
        unsigned char buf[32768];
        bool readOk = true;
        for (;;) {
            DWORD got = 0;
            if (!WinHttpReadData(req, buf, sizeof(buf), &got)) {
                err = NetErr(L"接收数据失败");
                netFail = true;
                readOk = false;
                break;
            }
            if (got == 0) break;
            if (body.size() + got > maxBytes) {
                err = L"下载内容超出大小上限";
                readOk = false;
                break;
            }
            body.insert(body.end(), buf, buf + got);
        }
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        if (!readOk) break;
        if (body.empty()) { err = L"服务器返回空内容"; break; }
        out.swap(body);
        WinHttpCloseHandle(session);
        return true;
    }
    WinHttpCloseHandle(session);
    if (err.empty()) err = L"跳转次数过多";
    return false;
}

// 网络层失败自动重试一次；HTTP 状态码等确定性失败不重试
bool HttpGet(const std::wstring& url, size_t maxBytes, std::vector<unsigned char>& out, std::wstring& err) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool netFail = false;
        if (HttpFetchOnce(url, maxBytes, out, err, netFail)) return true;
        if (!netFail) return false;
        if (attempt == 0) {
            err.clear();
            Sleep(800);
        }
    }
    return false;
}

// ===================== 清单解析 =====================

void ParseKV(const std::string& text, std::map<std::string, std::string>& kv) {
    kv.clear();
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // 去首尾空白
        size_t a = 0, b = line.size();
        while (a < b && (line[a] == ' ' || line[a] == '\t')) ++a;
        while (b > a && (line[b - 1] == ' ' || line[b - 1] == '\t')) --b;
        line = line.substr(a, b - a);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
        if (!k.empty()) kv[k] = v;
    }
}

const std::string& GetS(const std::map<std::string, std::string>& kv, const std::string& k) {
    static const std::string empty;
    const auto it = kv.find(k);
    return it == kv.end() ? empty : it->second;
}

unsigned long long GetU(const std::map<std::string, std::string>& kv, const std::string& k) {
    const std::string& v = GetS(kv, k);
    if (v.empty()) return 0;
    unsigned long long x = 0;
    for (char c : v) {
        if (c < '0' || c > '9') return 0;
        x = x * 10 + static_cast<unsigned long long>(c - '0');
        if (x > (1ULL << 40)) return 0;
    }
    return x;
}

// 资产文件名只允许纯名字：拒绝路径分隔符与 ..
bool SafeName(const std::wstring& s) {
    if (s.empty() || s.size() > 200) return false;
    if (s.find(L'/') != std::wstring::npos || s.find(L'\\') != std::wstring::npos ||
        s.find(L':') != std::wstring::npos || s.find(L"..") != std::wstring::npos)
        return false;
    return true;
}

bool FetchManifest(std::map<std::string, std::string>& kv, std::wstring& err) {
    std::vector<unsigned char> body;
    if (!HttpGet(ManifestUrl(), 256 * 1024, body, err)) return false;
    ParseKV(std::string(reinterpret_cast<const char*>(body.data()), body.size()), kv);
    if (GetS(kv, "version").empty() || GetS(kv, "exe_name").empty() ||
        GetS(kv, "exe_sha256").empty() || GetU(kv, "exe_size") == 0) {
        err = L"更新清单内容不完整";
        return false;
    }
    return true;
}

} // namespace

// ===================== 对外接口 =====================

std::wstring SelfPath() {
    wchar_t p[1024] = { 0 };
    const DWORD n = GetModuleFileNameW(nullptr, p, 1024);
    if (n == 0) return L"";
    return std::wstring(p, n);
}

Status Check(const std::wstring& selfPath, const std::wstring& currentVersion, Plan& plan) {
    plan = Plan{};
    std::map<std::string, std::string> kv;
    std::wstring err;
    if (!FetchManifest(kv, err)) {
        plan.message = err.empty() ? std::wstring(L"获取更新清单失败") : err;
        return Status::Error;
    }
    plan.version = Widen(GetS(kv, "version"));
    plan.exeName = Widen(GetS(kv, "exe_name"));
    plan.exeSize = GetU(kv, "exe_size");
    plan.exeSha = Widen(LowerAscii(GetS(kv, "exe_sha256")));
    if (!SafeName(plan.exeName) || plan.exeSize < 10000 || !IsHex64(plan.exeSha)) {
        plan.message = L"更新清单字段不合法";
        return Status::Error;
    }
    if (CmpVersion(plan.version, currentVersion) <= 0) return Status::UpToDate;

    std::vector<unsigned char> selfBytes;
    if (!ReadAll(selfPath, selfBytes)) {
        plan.message = L"读取当前程序失败";
        return Status::Error;
    }
    const std::string selfSha = LowerAscii(Narrow(Sha256Hex(selfBytes.data(), selfBytes.size())));
    selfBytes.clear();
    selfBytes.shrink_to_fit();

    for (int i = 0; i < 32; ++i) {
        const std::string p = "delta." + std::to_string(i) + ".";
        const std::string fromSha = LowerAscii(GetS(kv, p + "from_sha256"));
        if (fromSha.empty()) break;
        const std::wstring patch = Widen(GetS(kv, p + "patch"));
        const unsigned long long psz = GetU(kv, p + "patch_size");
        const std::wstring psha = Widen(LowerAscii(GetS(kv, p + "patch_sha256")));
        if (fromSha != selfSha) continue;
        if (!SafeName(patch) || psz == 0 || !IsHex64(psha)) continue;
        if (!plan.usePatch || psz < plan.patchSize) {
            plan.usePatch = true;
            plan.patchName = patch;
            plan.patchSize = psz;
            plan.patchSha = psha;
            plan.fromVersion = Widen(GetS(kv, p + "from_version"));
        }
    }
    return Status::Available;
}

bool Stage(const std::wstring& selfPath, const std::wstring& runtimeDir, const Plan& plan,
           bool& usedPatch, std::wstring& message) {
    usedPatch = plan.usePatch;
    const std::wstring murl = ManifestUrl();
    const size_t slash = murl.find_last_of(L'/');
    const std::wstring base = (slash == std::wstring::npos) ? L"" : murl.substr(0, slash + 1);

    std::vector<unsigned char> out;
    std::wstring err;
    if (plan.usePatch) {
        std::vector<unsigned char> patch;
        if (!HttpGet(base + plan.patchName, 32 * 1024 * 1024, patch, err)) {
            message = L"下载补丁失败：" + err;
            return false;
        }
        if (static_cast<unsigned long long>(patch.size()) != plan.patchSize) {
            message = L"补丁大小不符";
            return false;
        }
        if (Sha256Hex(patch.data(), patch.size()) != plan.patchSha) {
            message = L"补丁校验不通过";
            return false;
        }
        std::vector<unsigned char> self;
        if (!ReadAll(selfPath, self)) {
            message = L"读取当前程序失败";
            return false;
        }
        if (plan.exeSize == 0 || plan.exeSize > (256ULL << 20)) {
            message = L"目标大小异常";
            return false;
        }
        out.resize(static_cast<size_t>(plan.exeSize));
        ZSTD_DCtx* d = ZSTD_createDCtx();
        if (!d) {
            message = L"解码器初始化失败";
            return false;
        }
        const size_t r = ZSTD_decompress_usingDict(d, out.data(), out.size(),
                                                   patch.data(), patch.size(),
                                                   self.data(), self.size());
        ZSTD_freeDCtx(d);
        if (ZSTD_isError(r)) {
            message = L"补丁还原失败（当前程序与补丁基线不符）";
            return false;
        }
        if (r != out.size()) {
            message = L"补丁还原长度不符";
            return false;
        }
    } else {
        if (!HttpGet(base + plan.exeName, 64 * 1024 * 1024, out, err)) {
            message = L"下载更新包失败：" + err;
            return false;
        }
        if (static_cast<unsigned long long>(out.size()) != plan.exeSize) {
            message = L"更新包大小不符";
            return false;
        }
    }
    if (Sha256Hex(out.data(), out.size()) != plan.exeSha) {
        message = L"新版本校验不通过";
        return false;
    }

    const std::wstring newPath = selfPath + L".new";
    const std::wstring partPath = selfPath + L".new.part";
    if (!WriteAll(partPath, out.data(), out.size())) {
        message = L"写入暂存文件失败";
        return false;
    }
    if (!MoveFileExW(partPath.c_str(), newPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        message = L"暂存文件落盘失败（错误 " + std::to_wstring(GetLastError()) + L"）";
        DeleteFileW(partPath.c_str());
        return false;
    }

    std::wstring pend;
    pend += L"version=" + plan.version + L"\r\n";
    pend += L"sha256=" + plan.exeSha + L"\r\n";
    pend += L"size=" + std::to_wstring(plan.exeSize) + L"\r\n";
    pend += std::wstring(L"source=") + (plan.usePatch ? L"patch" : L"full") + L"\r\n";
    const std::string pendUtf8 = Narrow(pend);
    if (!WriteAll(Join(runtimeDir, L"update_pending.txt"), pendUtf8.data(), pendUtf8.size())) {
        DeleteFileW(newPath.c_str());
        message = L"写入更新记录失败";
        return false;
    }

    wchar_t head[32];
    _snwprintf_s(head, _TRUNCATE, L"v%s", plan.version.c_str());
    message = std::wstring(L"新版本 ") + head +
              (plan.usePatch ? L"（增量补丁 " + SizeText(plan.patchSize) + L"）"
                             : L"（完整包 " + SizeText(out.size()) + L"）") +
              L"已下载，将在退出时自动切换";
    return true;
}

bool SwapIfPending(const std::wstring& selfPath, const std::wstring& runtimeDir,
                   std::wstring& versionOut, std::wstring& errOut) {
    versionOut.clear();
    errOut.clear();
    const std::wstring pendPath = Join(runtimeDir, L"update_pending.txt");
    std::vector<unsigned char> raw;
    if (!ReadAll(pendPath, raw)) return false;      // 没有待切换的更新
    std::map<std::string, std::string> kv;
    ParseKV(std::string(reinterpret_cast<const char*>(raw.data()), raw.size()), kv);
    raw.clear();
    const std::wstring version = Widen(GetS(kv, "version"));
    const std::wstring want = Widen(LowerAscii(GetS(kv, "sha256")));
    const std::wstring newPath = selfPath + L".new";
    const std::wstring oldPath = selfPath + L".old";

    std::vector<unsigned char> staged;
    if (!IsHex64(want) || !ReadAll(newPath, staged) ||
        Sha256Hex(staged.data(), staged.size()) != want) {
        DeleteFileW(newPath.c_str());
        DeleteFileW(pendPath.c_str());
        errOut = L"暂存文件缺失或校验不通过，已丢弃";
        return false;
    }
    staged.clear();
    staged.shrink_to_fit();

    if (!MoveFileExW(selfPath.c_str(), oldPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        errOut = L"无法重命名当前程序（错误 " + std::to_wstring(GetLastError()) + L"）";
        return false;
    }
    if (!MoveFileExW(newPath.c_str(), selfPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD e = GetLastError();
        MoveFileExW(oldPath.c_str(), selfPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        errOut = L"替换程序失败（错误 " + std::to_wstring(e) + L"）";
        return false;
    }
    DeleteFileW(pendPath.c_str());
    versionOut = version;
    return true;
}

void CleanupStale(const std::wstring& selfPath, const std::wstring& runtimeDir) {
    if (selfPath.empty()) return;
    DeleteFileW((selfPath + L".old").c_str());
    DeleteFileW((selfPath + L".new.part").c_str());
    if (!FileExists(Join(runtimeDir, L"update_pending.txt")))
        DeleteFileW((selfPath + L".new").c_str());
}

} // namespace upd
