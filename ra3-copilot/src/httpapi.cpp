// httpapi.cpp - 进程内调试接口实现（winsock，仅 127.0.0.1）
// winsock2.h 必须在 windows.h 之前（否则 windows.h 会先拉进旧 winsock.h，导致 ws2tcpip.h 报错）
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "httpapi.h"
#include "overlay.h"
#include "features.h"
#include "hook.h"   // WriteRaw（poke 要能改 .text）
#include "actions.h"
#include "battlefield.h"
#include "protocol.h"
#include "aicmd.h"
#include "battle_catalog.h"
#include "scriptobj.h"
#include "scripttable.h"   // 战役目标表（自动识别关卡 + 一键完成目标）
#include "envprobe.h"      // 环境/版本采集（/env）
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>

namespace ra3 {
namespace {

SOCKET g_listen = INVALID_SOCKET;
volatile LONG g_stop = 0;
HANDLE g_httpThread = nullptr;   // 留句柄给 HttpApiJoin（热重载卸载时等线程真退出）

// ---- 脑机接口（MCP）遥测（2026-10-16 起取消「总闸」）----
// 监听只绑 127.0.0.1；把接口交给 AI 即视为授权，故不再拦截任何变更请求。
volatile LONG g_aiOpen = 1;      // 恒开放（保留字段，供 /ai/status 与面板显示兼容）
volatile LONG g_aiCalls = 0;     // 带 ai=1 的调用计数（纯遥测）
volatile LONG g_aiRejects = 0;   // 历史遗留，恒 0
const int kAiLogMax = 64;
struct AiLine { char t[16]; char text[152]; };
AiLine   g_aiLog[kAiLogMax];
volatile LONG g_aiLogHead = 0, g_aiLogCount = 0;
CRITICAL_SECTION g_aiCs;
volatile LONG g_aiCsInit = 0;

void AiCsEnter() { EnterCriticalSection(&g_aiCs); }
void AiCsLeave() { LeaveCriticalSection(&g_aiCs); }
void AiCsInit() {
    if (InterlockedCompareExchange(&g_aiCsInit, 1, 0) == 0) InitializeCriticalSection(&g_aiCs);
}

// ---- 命令槽：HTTP 线程 → 渲染线程 ----
// state: 0=空 1=待执行 2=已完成
struct CmdSlot {
    volatile LONG state;
    int  fn;
    int  a1;
    int  a2;
    int  a3;
    int  a4;
    int  a5;
    int  a6;
    char out[4096];
};
CmdSlot g_cmd;
const int kCmdWaitMs = 2500;

void CmdReply(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    _vsnprintf_s(g_cmd.out, sizeof(g_cmd.out), _TRUNCATE, fmt, ap);
    va_end(ap);
}

// ---- JSON 小工具 ----
int JsonEsc(char* dst, int n, const char* s) {
    int w = 0;
    auto put = [&](char c) { if (w < n - 1) dst[w++] = c; };
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s ? s : ""); *p; ++p) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { put('\\'); put(static_cast<char>(c)); }
        else if (c < 0x20) { put(' '); }
        else put(static_cast<char>(c));
    }
    dst[w] = 0;
    return w;
}

// 把「单价目录名」按哈希取显示名
const char* NmOf(uint32_t h) {
    const BattleObj* o = BattleLookup(h);
    return o ? o->name : "?";
}

// ---- 战场快照 JSON（只读；在 HTTP 线程执行，不调游戏函数）----
int BuildSnapshot(char* buf, int n, bool enemyOnly) {
    BattleSummary s;
    ScanBattlefield(&s, false);          // 走缓存（TTL 内不重扫）
    int w = 0;
#define AP(...) w += _snprintf_s(buf + w, n - w, _TRUNCATE, __VA_ARGS__)
    AP("{\"ok\":1,\"tick\":%u,\"player\":%d,\"money\":%d,\"selection\":%d",
       (unsigned)s.tickNow, LocalPlayerId(), (int)LocalMoney(), SelectedCount());
    AP(",\"me\":{\"units\":%d,\"structs\":%d}", s.localUnits, s.localStructs);

    // 选中单位（按哈希聚合）
    AP(",\"selected\":[");
    {
        uint32_t hs[64]; int cs[64];
        int k = SelectedHashHistogram(hs, cs, 64);
        for (int i = 0; i < k; ++i) {
            char nm[96]; JsonEsc(nm, sizeof(nm), NmOf(hs[i]));
            AP("%s{\"name\":\"%s\",\"hash\":\"0x%08X\",\"n\":%d}",
               i ? "," : "", nm, (unsigned)hs[i], cs[i]);
        }
    }
    AP("]");

    // 我方构成 + 敌方明细
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 0 && enemyOnly) continue;     // /enemy 只出敌方
        AP(pass == 0 ? ",\"myUnits\":[" : ",\"enemies\":[");
        int first = 1;
        for (int i = 0; i < s.owners && i < 16; ++i) {
            const BattleOwner& o = s.list[i];
            if (pass == 0 && !o.isLocal) continue;
            if (pass == 1 && o.isLocal) continue;
            if (pass == 1 && o.playable == 0) continue;   // 敌方只列有战斗力的
            if (pass == 0) {
                for (int j = 0; j < o.topN; ++j) {
                    char nm[96]; JsonEsc(nm, sizeof(nm), o.top[j].name);
                    AP("%s{\"name\":\"%s\",\"n\":%d}", first ? "" : ",", nm, o.top[j].count);
                    first = 0;
                }
            } else {
                const char* side = (o.side >= 0 && o.side < B_SIDE_COUNT)
                                   ? kBattleSideNames[o.side] : "?";
                char sideEsc[32]; JsonEsc(sideEsc, sizeof(sideEsc), side);
                AP("%s{\"idx\":%d,\"units\":%d,\"structs\":%d,\"side\":\"%s\",\"top\":[",
                   first ? "" : ",", o.idx, o.units, o.structs, sideEsc);
                for (int j = 0; j < o.topN; ++j) {
                    char nm[96]; JsonEsc(nm, sizeof(nm), o.top[j].name);
                    AP("%s{\"name\":\"%s\",\"n\":%d}", j ? "," : "", nm, o.top[j].count);
                }
                AP("]}");
                first = 0;
            }
        }
        AP("]");
    }

    AP(",\"totals\":{\"playable\":%d,\"unknown\":%d}", s.totalPlayable, s.totalUnknown);
    AP(",\"scan\":{\"ms\":%u,\"mb\":%d,\"vt\":\"0x%08X\",\"cached\":%d}}",
       (unsigned)s.elapsedMs, s.scannedMb, (unsigned)BattleThingVtable(), s.fromCache ? 1 : 0);
#undef AP
    return w;
}

// ---- RE 小工具（安全访问：先 VirtualQuery 校验页属性，再 SEH 兜底；Linux/clang 无 SEH 同样不崩）----
bool IsMemReadable(uintptr_t at, size_t n) {
    if (at < 0x10000 || n == 0 || at + n < at) return false;
    uintptr_t cur = at;
    const uintptr_t end = at + n;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi))) return false;
        if (mbi.State != MEM_COMMIT) return false;
        const DWORD p = mbi.Protect & 0xFF;
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
        if (p != PAGE_READONLY && p != PAGE_READWRITE && p != PAGE_WRITECOPY &&
            p != PAGE_EXECUTE_READ && p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY)
            return false;
        const uintptr_t regEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regEnd <= cur) return false;
        cur = regEnd;
    }
    return true;
}
bool IsMemWritable(uintptr_t at, size_t n) {
    if (at < 0x10000 || n == 0 || at + n < at) return false;
    uintptr_t cur = at;
    const uintptr_t end = at + n;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi))) return false;
        if (mbi.State != MEM_COMMIT) return false;
        const DWORD p = mbi.Protect & 0xFF;
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
        if (p != PAGE_READWRITE && p != PAGE_WRITECOPY &&
            p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY)
            return false;
        const uintptr_t regEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regEnd <= cur) return false;
        cur = regEnd;
    }
    return true;
}
bool RdBytes(uintptr_t at, void* dst, size_t n) {
    if (!IsMemReadable(at, n)) return false;
    __try { memcpy(dst, reinterpret_cast<const void*>(at), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool WrDword(uintptr_t at, uint32_t v) {
    if (!IsMemWritable(at, sizeof(uint32_t))) return false;
    __try { *reinterpret_cast<uint32_t*>(at) = v; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
uintptr_t ModBase() { return reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr)); }

// 按 RVA 调用游戏函数（渲染线程内，SEH 包裹）。cc: 0=cdecl 1=fastcall
uintptr_t CallRva(uint32_t rva, int cc, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    uintptr_t fn = ModBase() + rva;
    uintptr_t ret = 0;
    if (cc) {
        typedef uintptr_t(__fastcall* F)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
        __try { ret = ((F)fn)(a0, a1, a2, a3, 0); } __except (EXCEPTION_EXECUTE_HANDLER) { ret = 0xDEADDEADu; }
    } else {
        typedef uintptr_t(__cdecl* F)(uint32_t, uint32_t, uint32_t, uint32_t);
        __try { ret = ((F)fn)(a0, a1, a2, a3); } __except (EXCEPTION_EXECUTE_HANDLER) { ret = 0xDEADDEADu; }
    }
    return ret;
}

// ---- P2 指挥层：正统 thiscall 调用器已抽到 aicmd.cpp（ra3::CallThisFn / OrderAttack / OrderMoveTo）----

// Coord3D 传参 scratch（DLL 自有内存，不经游戏堆；渲染线程/HTTP 线程写都安全）
static float g_coordScratch[8];   // 两组：[0..2] 主 [4..6] 备

// 脚本动作字符串参数：[0]=动作名 [1..3]=参数。命令槽只带 int，串走这里；
// HTTP 线程写 → 渲染线程读，PostAndWaitN 串行化，无并发。
static char g_scriptArgs[4][96];

// RE 实验用：往 DLL 自有内存里放 C 字符串，回地址给 /aicall 当参数。
// 引擎里大量接口收的是 interned name key / const char*，没有这块就没法按名字查模板。
static char g_strScratch[8][128];

// /aicall 改投游戏主线程：0x6DDC40 在渲染线程跑时撞对象（C0000005 @0x6DDC65，2026-11-07）。
// 本构建 __try 是空操作，护栏靠调用方只传已验证的 this；投递本身用删除功能的同一条通道。
struct ThisCallReq {
    uintptr_t fn, thiz, a0, a1, a2;
    int na;
    uintptr_t ret;
};
int ThisCallOnMainThunk(void* p) {
    ThisCallReq* r = static_cast<ThisCallReq*>(p);
    r->ret = CallThisFn(r->fn, r->thiz, r->a0, r->a1, r->a2, r->na);
    return 0;
}

// 自动落点候选：几何在 HTTP 线程算（只读样本），引擎校验与召唤在渲染线程。
// PostAndWaitN 串行化 → 两个线程不会同时碰这份缓冲。
static ra3::AutoPlaceCand g_autoCand[4];
static int  g_autoCandN = 0;
static char g_autoDiag[256];

// 在渲染线程里执行（由 HttpApiPump 调用）
void ExecCmd(CmdSlot& c) {
    switch (c.fn) {
    case 1: {   // 诊断文本（含调用游戏函数，必须在本线程）
        int n = DiagText(c.out, (int)sizeof(c.out));
        (void)n;
        break;
    }
    case 2: {   // 哈希 -> 模板（同样调用游戏函数）
        uintptr_t t = ResolveTemplate((uint32_t)c.a1);
        CmdReply("hash %08X -> template %08X", (unsigned)c.a1, (unsigned)t);
        break;
    }
    case 4: {   // copy
        int r = ActCopySelected();
        CmdReply(r > 0 ? "ok copy=1" : "fail copy: %s", r > 0 ? "" : SummonLastError());
        break;
    }
    case 5: {   // 预设增援 ×8（基于 CE 的 We Need Back）
        int r = ActSummonSquad();
        CmdReply(r > 0 ? "ok wnb=%d" : "fail wnb: %s", r, r > 0 ? "" : SummonLastError());
        break;
    }
    case 6:     // 基地车
        CmdReply(SummonMCV() ? "ok mcv" : "fail mcv: %s", SummonLastError());
        break;
    case 7:     // 收编
        CmdReply("capture=%d %s", ActSetOwner(), SummonLastError());
        break;
    case 8: {   // 摧毁选中
        const int r = ActKillSelected();
        if (r > 0) CmdReply("kill=%d", r);
        else       CmdReply("kill=%d %s", r, SummonLastError());
        break;
    }
    case 9:     // 满级
        CmdReply("rank=%d %s", ActRank(), SummonLastError());
        break;
    case 10:    // 速度：a1 >= 0 = 档位 mode；a1 < 0 = 按 a2 的绝对速度值（滑条）
        if (c.a1 < 0) CmdReply("speed=%.0f units=%d", (float)c.a2, ActSpeedValue((float)c.a2));
        else          CmdReply("speed=%d", ActSpeed(c.a1));
        break;
    case 11:    // 血量 mode
        CmdReply("health=%d", ActHealth(c.a1));
        break;
    case 12: {   // 召唤：a1=hash a2=count a3=teamOverride(0=本地玩家)
        const bool ok = SummonByHashFor((uint32_t)c.a1, c.a2 > 0 ? c.a2 : 1,
                                        (uintptr_t)(uint32_t)c.a3, false, "api");
        uintptr_t objs[20];
        const int nobj = LastCreatedObjs(objs, 20);
        char list[192] = { 0 };
        int w = 0;
        for (int i = 0; i < nobj && w < (int)sizeof(list) - 12; ++i)
            w += _snprintf_s(list + w, sizeof(list) - w, _TRUNCATE,
                             "%s%08X", i ? "," : "", (unsigned)objs[i]);
        float lp[4] = { 0, 0, 0, 1 }; const char* lsrc = "?";
        LastSpawnPos(lp, &lsrc);
        CmdReply("summon=%d hash=%08X objs=[%s] at=%.0f,%.0f,%.0f via=%s %s",
                 ok ? 1 : 0, (unsigned)(uint32_t)c.a1, list, lp[0], lp[1], lp[2], lsrc, SummonLastError());
        break;
    }
    case 13: {   // 空投 idx count
        OverlaySetCrate(c.a1, c.a2 > 0 ? c.a2 : 1);
        CmdReply("crate=%d %s", DropCrate(0, c.a2 > 0 ? c.a2 : 1, true) ? 1 : 0, SummonLastError());
        break;
    }
    case 14:    // 开关 f=索引 on=0/1
        if (c.a1 >= 0 && c.a1 < FID_COUNT) SetFeature(c.a1, c.a2 != 0);
        CmdReply("ok toggle %d=%d", c.a1, c.a2);
        break;
    case 15:    // 免费建造
        CmdReply("freebuild=%d", SetFreeBuild(c.a1 != 0) ? 1 : 0);
        break;
    case 16:    // 任意动作：按 RunActionById
        CmdReply("act=%d", 1);
        break;
    case 17: {  // poke: a1=addr a2=type(0=u32 1=f32 2=u8 3=u16) a3=val
        uintptr_t at = (uintptr_t)(uint32_t)c.a1;
        uint32_t v = (uint32_t)c.a3;
        bool ok = false;
        // 走 WriteRaw：自动改页保护，所以既能写数据段也能写 .text（RE 实验要改代码）
        if (c.a2 == 2)      { uint8_t  b = (uint8_t)v;  ok = WriteRaw(at, &b, 1); }
        else if (c.a2 == 3) { uint16_t h = (uint16_t)v; ok = WriteRaw(at, &h, 2); }
        else                { ok = WriteRaw(at, &v, 4); }
        CmdReply("poke %08X <- %08X : %s", (unsigned)at, v, ok ? "ok" : "fail");
        break;
    }
    case 18: {  // call: a1=rva a2=cc a3,a4,a5=args（a0 由 a3 起）
        uintptr_t r = CallRva((uint32_t)c.a1, c.a2, (uint32_t)c.a3, (uint32_t)c.a4, (uint32_t)c.a5, 0);
        CmdReply("call rva=%X ret=%08X %s", (unsigned)c.a1, (unsigned)r,
                 r == 0xDEADDEADu ? "(EXCEPTION)" : "");
        break;
    }
    case 20: {  // aicall: a1=fnVA a2=this a3..a5=栈参a0,a1,a2 a6=栈参数量(0..3)
        // 必须投游戏主线程：本槽位本身在渲染线程跑，直接调会把逻辑线程的对象踩坏。
        ThisCallReq req = { (uintptr_t)c.a1, (uintptr_t)c.a2,
                            (uintptr_t)c.a3, (uintptr_t)c.a4, (uintptr_t)c.a5, (int)c.a6, 0 };
        if (!CallOnGameThread(ThisCallOnMainThunk, &req, nullptr, 2000)) {
            CmdReply("aicall fn=%08X this=%08X 未执行：游戏主线程 2 秒未响应",
                     (unsigned)c.a1, (unsigned)c.a2);
            break;
        }
        uintptr_t r = req.ret;
        if (r == 0xDEADDEADu) {
            uintptr_t ea = 0; uint32_t ec = 0; LastThisCallExc(&ea, &ec);
            CmdReply("aicall fn=%08X this=%08X ret=DEADDEAD exc@%08X code=%08X",
                     (unsigned)c.a1, (unsigned)c.a2, (unsigned)ea, ec);
        } else
            CmdReply("aicall fn=%08X this=%08X ret=%08X", (unsigned)c.a1, (unsigned)c.a2, (unsigned)r);
        break;
    }
    case 22: {  // protocol: a1=act(0=points 1=science 2=授予技能 3=全协议 4=快速 5=禁用 20=快照 21=差分)
        const int act = (int)c.a1;
        if (act == 0) {
            const int n = (int)c.a2;
            const bool ok = ProtocolSetPoints(n);
            CmdReply("protocol points <- %d : %s", n, ok ? "ok" : "fail");
        } else if (act == 1) {
            const bool ok = ProtocolSetScience(399.0f);
            CmdReply("protocol science <- 399.0f : %s", ok ? "ok" : "fail");
        } else if (act == 2) {          // 授予技能（索引见 /protocol?act=read 的 count）
            char out[224] = { 0 };
            const int r = ProtoGrantPower((int)c.a3, out, sizeof(out));
            CmdReply("protocol grant %d %s", r, out);
        } else if (act == 3 + 0 || act == 3 || act == 4 || act == 5) {
            const int which = act - 3;
            const bool on = c.a4 != 0;
            const bool ok = ProtocolSetToggle(which, on);
            CmdReply("protocol toggle %d=%d : %s", which, on ? 1 : 0, ok ? "ok" : "fail");
        } else if (act == 8) {          // 解锁科技
            char out[224] = { 0 };
            const int r = ProtoGrantTech((int)c.a3, out, sizeof(out));
            CmdReply("protocol tech %d %s", r, out);
        } else if (act == 20) {
            const bool ok = PlayerFieldsSnap();
            CmdReply("protocol snap : %s", ok ? "ok（现在去游戏里买一个协议，再调 act=21）" : ProtocolLastError());
        } else if (act == 50) {          // heapsnap: 全堆页级基线
            int pages = 0;
            const bool ok = HeapPageSnap(&pages);
            CmdReply("heap snap %d 页 : %s", pages, ok ? "ok（去场上展开/召唤目标阵营基地，再调 heapdiff）" : ProtocolLastError());
        } else if (act == 51) {          // heapdiff: 列变化页并抓下变化后的字节
            static char out[4200];
            out[0] = 0;
            HeapPageDiff(out, sizeof(out), (int)c.a2);
            CmdReply("%s", out);
        } else if (act == 52) {          // pagediff: 撤销操作后再调，打印翻转的 u32
            static char out[4200];
            out[0] = 0;
            HeapPageDetail(out, sizeof(out));
            CmdReply("%s", out);
        } else if (act == 30) {          // unlock: 写协议格解锁索引（n=-1 视为「解锁到最后一格」）
            int n = (int)c.a2;
            const int total = ProtocolSlotTotal();
            if (n < 0 && total > 0) n = total - 1;
            const bool ok = ProtocolSetUnlockIndex(n);
            CmdReply("protocol unlock idx=%d/%d : %s", n, total, ok ? "ok" : ProtocolLastError());
        } else if (act == 31) {          // slot: 读解锁进度
            CmdReply("protocol unlock=%d/%d progress=%.1f points=%d",
                     ProtocolUnlockIndex(), ProtocolSlotTotal(), ProtocolProgress(), ProtocolPoints());
        } else if (act == 32) {          // ui: 协议格刷新遥测（按 esi 去重，取最新一轮）
            using namespace ra3;
            char out[3900] = { 0 };
            int w = 0;
            int k = _snprintf_s(out, sizeof(out), _TRUNCATE,
                                "pa=%u pc=%u\n", g_paCount, g_pcCount);
            if (k > 0) w = k;
            for (int i = (int)g_paCount - 1; i >= 0 && w < 3600; --i) {
                const uint32_t* r = &g_paBuf[i * 4];
                bool dup = false;
                for (int j = i + 1; j < (int)g_paCount; ++j)
                    if (g_paBuf[j * 4] == r[0]) { dup = true; break; }
                if (dup) continue;
                k = _snprintf_s(out + w, sizeof(out) - w, _TRUNCATE,
                                "slot esi=%08X obj=%08X raw=%u forced=%u\n",
                                r[0], r[1], r[2], r[3]);
                if (k > 0) w += k; else break;
            }
            CmdReply("%s", out);
        } else if (act == 33) {          // ui: 协议格点击遥测
            using namespace ra3;
            char out[3900] = { 0 };
            int w = 0;
            int k = _snprintf_s(out, sizeof(out), _TRUNCATE, "tap=%u\n", g_pcCount);
            if (k > 0) w = k;
            for (int i = 0; i < (int)g_pcCount && w < 3700; ++i) {
                const uint32_t* r = &g_pcBuf[i * 6];
                const unsigned begin = r[4], end = r[5];
                const int n = (begin && end && end >= begin) ? (int)((end - begin) / 4) : -1;
                k = _snprintf_s(out + w, sizeof(out) - w, _TRUNCATE,
                                "tap esi=%08X par=%08X obj=%08X own=%u list=%08X..%08X n=%d\n",
                                r[0], r[1], r[2], r[3], begin, end, n);
                if (k > 0) w += k; else break;
            }
            CmdReply("%s", out);
        } else if (act == 41) {          // owned: 读已购协议 id 列表
            const int n = ProtocolOwnedCount();
            char out[1200] = { 0 };
            int w = 0;
            int k = _snprintf_s(out, sizeof(out), _TRUNCATE, "owned=%d:", n);
            if (k > 0) w = k;
            for (int i = 0; i < n && w < 1100; ++i) {
                uint32_t id = 0;
                if (!ProtocolOwnedAt(i, &id)) break;
                k = _snprintf_s(out + w, sizeof(out) - w, _TRUNCATE, " %08X", id);
                if (k > 0) w += k; else break;
            }
            CmdReply("%s", out);
        } else if (act == 40) {          // claim: 直接把 protocol id 塞进已购列表
            const bool ok = ProtocolClaimId((uint32_t)c.a2);
            CmdReply("protocol claim id=%08X : %s", (unsigned)c.a2, ok ? "ok" : ProtocolLastError());
        } else if (act == 34) {          // ui: 清零遥测
            using namespace ra3;
            g_paCount = 0;
            g_pcCount = 0;
            CmdReply("protoui reset");
        } else if (act == 26) {          // pscan mark: 扫描「值==n」的 u32
            uint32_t cnt = 0;
            PScanMark((uint32_t)c.a2, &cnt);
            CmdReply("pscan mark val=%u 命中=%u（花掉它之后用 act=27&n=新值）", (unsigned)c.a2, cnt);
        } else if (act == 27) {          // pscan filter: 在命中里筛「现在==n」
            char o6[300] = { 0 };
            uint32_t cnt = 0;
            PScanFilter((uint32_t)c.a2, &cnt, o6, sizeof(o6));
            CmdReply("pscan filter val=%u 剩余=%u %s", (unsigned)c.a2, cnt, o6);
        } else if (act == 24) {
            const bool ok = PlayerDeepSnap();
            CmdReply("protocol deepsnap : %s", ok ? "ok（现在买一个协议，再调 act=25）" : ProtocolLastError());
        } else if (act == 25) {
            char out[900] = { 0 };
            PlayerDeepDiff(out, sizeof(out));
            CmdReply("protocol deepdiff %s", out);
        } else if (act == 22) {
            const bool ok = PlayerFieldsCalibrate();
            CmdReply("protocol calib : %s", ok ? "ok（已排除漂移字段，现在去买一个协议）" : ProtocolLastError());
        } else if (act == 21) {
            char out[512] = { 0 };
            PlayerFieldsDiff(out, sizeof(out));
            CmdReply("protocol diff %s", out);
        } else {
            char dg[160] = { 0 };
            ProtocolDiag(dg, sizeof(dg));
            CmdReply("protocol points=%d science=%.1f all=%d fast=%d disable=%d powers=%d | %s",
                     ProtocolPoints(), ProtocolScience(),
                     ProtocolGetToggle(0) ? 1 : 0,
                     ProtocolGetToggle(1) ? 1 : 0,
                     ProtocolGetToggle(2) ? 1 : 0,
                     ProtocolCount(), dg);
        }
        break;
    }

    case 21: {  // order: a1=unit(Thing) a2=act(0=attack 1=move 2=idle) a3=target(Thing) a4..a6=xyz(float位)
        const uintptr_t unit = (uintptr_t)(uint32_t)c.a1;
        const int act = c.a2;
        bool ok = false;
        if (act == 0)      ok = OrderAttack(unit, (uintptr_t)(uint32_t)c.a3);
        else if (act == 1) {
            float pos[3];
            pos[0] = *(float*)&c.a4; pos[1] = *(float*)&c.a5; pos[2] = *(float*)&c.a6;
            ok = OrderMoveTo(unit, pos);
        } else if (act == 2) ok = OrderIdle(unit);
        CmdReply("order act=%d unit=%08X target=%08X -> %s",
                 act, (unsigned)unit, (unsigned)(uint32_t)c.a3, ok ? "ok" : AicmdLastError());
        break;
    }
    case 19: {  // 创建后处理链：a1=team(0=本地玩家) a2=obj a3=runA a4=runB
        uintptr_t team = (uintptr_t)(uint32_t)c.a1;
        if (!team) team = LocalPlayerObj();
        const bool ok = PostProcessCall(team, (uintptr_t)(uint32_t)c.a2, c.a3 != 0, c.a4 != 0);
        CmdReply("postproc(P%s%s) team=%08X obj=%08X : %s",
                 c.a3 ? "A" : "", c.a4 ? "B" : "", (unsigned)team,
                 (unsigned)(uint32_t)c.a2, ok ? "ok" : PostProcLastError());
        break;
    }
    case 43: {  // pmod: 取玩家身上的模块（g_scriptArgs[0]=类名），用于定位任务目标模块
        const uintptr_t player = LocalPlayerObj();
        if (!player) { CmdReply("pmod: 本地玩家对象未抓到（进局后点一下资源再试）"); break; }
        const uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
        uint32_t mgr = 0, key = 0, mod = 0;
        if (!RdBytes(0x00D07338, &mgr, 4) || !mgr) { CmdReply("pmod: [0xD07338] 不可读"); break; }
        __try {
            // 0x98ACB0(this=[0xD07338], const char*) -> 名字 intern 后的 key
            typedef uint32_t (__thiscall* Intern_t)(void*, const char*);
            key = ((Intern_t)(base + 0x0098ACB0u))((void*)(uintptr_t)mgr, g_scriptArgs[0]);
            // 0x6DD950(this, key) -> module*
            typedef uint32_t (__thiscall* Find_t)(void*, uint32_t);
            mod = ((Find_t)(base + 0x006DD950u))((void*)(uintptr_t)player, key);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            CmdReply("pmod: 调用抛异常（已拦截）key=%08X", key);
            break;
        }
        if (!mod) {
            CmdReply("pmod %s: player=%08X key=%08X 无此模块",
                     g_scriptArgs[0], (unsigned)player, key);
            break;
        }
        uint32_t w[8] = { 0 };
        for (int i = 0; i < 8; ++i) RdBytes((uintptr_t)mod + 4u * i, &w[i], 4);
        CmdReply("pmod %s: player=%08X key=%08X mod=%08X\n+00=%08X +04=%08X +08=%08X +0C=%08X"
                 "\n+10=%08X +14=%08X +18=%08X +1C=%08X",
                 g_scriptArgs[0], (unsigned)player, key, mod,
                 w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        break;
    }
    case 42: {  // flagmk: 给还没出现过的 flag 建表项（g_scriptArgs[0]=名字，a1=写值，-1=只建）
        const uintptr_t node = ScriptFlagEnsure(g_scriptArgs[0]);
        if (!node) {
            CmdReply("flagmk %s : %s", g_scriptArgs[0], ScriptFlagLastError());
            break;
        }
        const int wr = (c.a1 < 0) ? -1 : ScriptFlagWrite(node, c.a1 ? 1 : 0);
        CmdReply("flagmk %s -> node=%08X write=%d %s", g_scriptArgs[0],
                 (unsigned)node, wr, ScriptFlagLastError());
        break;
    }
    case 23: {  // 落点查询：a1=kind(0 视野中心 / 1 选中单位 / 2 光标 / 3 自动)
        char j[320] = { 0 };
        SpawnPointJson(j, sizeof(j), c.a1);
        CmdReply("%s", j);
        break;
    }
    case 24: {  // 单位状态：a1=kind(-1=重置全部) a2=on(1 施加 / 0 解除) a3=时长(秒)
        if (c.a1 == -1)
            CmdReply("status reset -> %d %s", ActStatusReset(), SummonLastError());
        else
            CmdReply("status %s(%d) %s -> %d %s",
                     UnitStatusName(c.a1), c.a1, c.a2 ? "apply" : "remove",
                     ActUnitStatus(c.a1, c.a2, c.a3), SummonLastError());
        break;
    }
    case 25: {  // burst: a1=hash a2=delayMs(0=同帧) —— 创建箱子并引爆
        const int r = ActBurstCrate((uint32_t)c.a1, (int)c.a2);
        CmdReply("burst=%d obj=%08X %s", r, (unsigned)BurstLastObj(), BurstLastError());
        break;
    }
    case 31: {  // aidx: 脚本动作表按名字查 id（g_scriptArgs[0]=动作名）
        char o7[256] = { 0 };
        const int ia = ActionIndexByName(g_scriptArgs[0], o7, sizeof(o7));
        CmdReply("aidx %d %s", ia, o7);
        break;
    }
    case 35: {  // power: 设置技能栏按钮状态（g_scriptArgs[0]=技能名 [1]=state [2]=玩家）
        char o10[320] = { 0 };
        const int rs = ProtoSetPowerState(g_scriptArgs[0], g_scriptArgs[1],
                                          g_scriptArgs[2][0] ? g_scriptArgs[2] : "<This Player>",
                                          o10, sizeof(o10));
        CmdReply("power r=%d %s", rs, o10);
        break;
    }
    case 36: {  // 自动落点 + 召唤：a1=hash a2=count a3=teamOverride（候选已由 HTTP 线程算好）
        const uint32_t h = (uint32_t)c.a1;
        float p[3] = { 0.f, 0.f, 0.f };
        char pd[256] = { 0 };
        const int pick = AutoPlacePick(g_autoCand, g_autoCandN, h, 0.f, p, pd, sizeof(pd));
        if (pick < 0) { CmdReply("fail auto-place: 无候选"); break; }
        SetSummonPosOverride(true, p[0], p[1], p[2]);
        const bool ok = SummonByHashFor(h, c.a2 > 0 ? c.a2 : 1,
                                        (uintptr_t)(uint32_t)c.a3, false, "auto-place");
        float lp[4] = { 0, 0, 0, 1 }; const char* lsrc = "?";
        LastSpawnPos(lp, &lsrc);
        CmdReply("summon=%d at=%.0f,%.0f,%.0f verified=%d | %s | scan: %s %s",
                 ok ? 1 : 0, lp[0], lp[1], lp[2], pick, pd, g_autoDiag, SummonLastError());
        break;
    }
    case 37: {  // 自动落点推荐（只给点，不召唤）：a1=hash
        const uint32_t h = (uint32_t)c.a1;
        float p[3] = { 0.f, 0.f, 0.f };
        char pd[256] = { 0 };
        const int pick = AutoPlacePick(g_autoCand, g_autoCandN, h, 0.f, p, pd, sizeof(pd));
        if (pick < 0) { CmdReply("{\"ok\":0,\"why\":\"no-candidate\"}"); break; }
        CmdReply("{\"ok\":1,\"x\":%.1f,\"y\":%.1f,\"z\":%.1f,\"verified\":%d,"
                 "\"candidates\":%d,\"pick\":\"%s\",\"scan\":\"%s\"}",
                 p[0], p[1], p[2], pick, g_autoCandN, pd, g_autoDiag);
        break;
    }
    case 34: {  // allclearance: 一次性授予当前阵营的全部许可等级（Upgrade_*Tech* / RANK*）
        char o9[384] = { 0 };
        const int rc = ProtoGrantAllClearance(o9, sizeof(o9));
        CmdReply("allclearance r=%d %s", rc, o9);
        break;
    }
    case 33: {  // upgrade: g_scriptArgs[0]=名字，a1=mode(2=Upgrade 1=PlayerTech)
        char o8[256] = { 0 };
        const int ru = ProtoGrantUpgrade(g_scriptArgs[0], (int)c.a1, o8, sizeof(o8));
        CmdReply("upgrade r=%d %s", ru, o8);
        break;
    }
    case 32: {  // grantlist: 协议目录分页（官方中文名 + 阵营 + 内部名）
        const int total = ProtocolPickCount();
        int from = atoi(g_scriptArgs[0][0] ? g_scriptArgs[0] : "0");
        int want = atoi(g_scriptArgs[1][0] ? g_scriptArgs[1] : "40");
        if (from < 0) from = 0;
        if (want <= 0) want = 40;
        if (want > 60) want = 60;
        static char body[3500];
        int w = 0, cnt = 0;
        body[0] = 0;
        for (int i = from; i < total && cnt < want; ++i, ++cnt) {
            const int k = _snprintf_s(body + w, sizeof(body) - w, _TRUNCATE, "%d\t%s\t%s\t%s\n",
                                      i, ProtocolPickZh(i), ProtocolPickFaction(i), ProtocolPickId(i));
            if (k < 0) break;
            w += k;
        }
        CmdReply("total=%d from=%d count=%d\n%s", total, from, cnt, body);
        break;
    }
    case 30: {  // grant: 按名字授予 SpecialPower（g_scriptArgs[0]=技能名 [1]=玩家过滤器）
        char o6[512] = { 0 };
        const int rg = ProtoGrantByName(g_scriptArgs[0],
                                        g_scriptArgs[1][0] ? g_scriptArgs[1] : "<This Player>",
                                        o6, sizeof(o6));
        CmdReply("grant r=%d %s", rg, o6);
        break;
    }
    case 27: {  // action: 引擎脚本动作，动作名与参数取自 g_scriptArgs；a4=mode
        char o2[512] = { 0 };
        const int r = LuaExecuteAction(g_scriptArgs[0],
                                       g_scriptArgs[1][0] ? g_scriptArgs[1] : nullptr,
                                       g_scriptArgs[2][0] ? g_scriptArgs[2] : nullptr,
                                       g_scriptArgs[3][0] ? g_scriptArgs[3] : nullptr,
                                       o2, sizeof(o2), (int)c.a4);
        CmdReply("%s", o2);
        (void)r;
        break;
    }
    case 26: {  // buildable: a1..a3=xyz(float) a4=模板哈希 a5=angle(float) a6=options
        const float bx = *(float*)&c.a1, by = *(float*)&c.a2, bz = *(float*)&c.a3;
        const int r = BuildableAt(bx, by, bz, (uint32_t)c.a4, *(float*)&c.a5, (uint32_t)c.a6);
        if (r < 0)
            CmdReply("buildable (%.1f,%.1f,%.1f) hash=%08X -> 失败 %s",
                     bx, by, bz, (unsigned)(uint32_t)c.a4, BuildableLastError());
        else
            CmdReply("buildable (%.1f,%.1f,%.1f) hash=%08X angle=%.1f opts=%04X -> code=%d%s",
                     bx, by, bz, (unsigned)(uint32_t)c.a4, *(float*)&c.a5,
                     (unsigned)(uint32_t)c.a6, r, r == 0 ? " 可建" : " 不可建");
        break;
    }
    case 29: {  // luatest: Lua 栈自检
        char o4[512] = { 0 };
        LuaSelfTest(g_scriptArgs[0], o4, sizeof(o4));
        CmdReply("%s", o4);
        break;
    }
    case 28: {  // lua: a1=RVA，参数取自 g_scriptArgs[0..2]（只支持名字串）
        char o3[512] = { 0 };
        LuaCallRva((uint32_t)c.a1,
                   g_scriptArgs[0][0] ? g_scriptArgs[0] : nullptr,
                   g_scriptArgs[1][0] ? g_scriptArgs[1] : nullptr,
                   g_scriptArgs[2][0] ? g_scriptArgs[2] : nullptr,
                   o3, sizeof(o3));
        CmdReply("%s", o3);
        break;
    }
    case 40: {  // flag: g_scriptArgs[0]=名字 a1=on a2=节点地址（HTTP 线程已解析好）
        const uintptr_t node = (uintptr_t)(intptr_t)c.a2;
        if (!g_scriptArgs[0][0]) { CmdReply("flag: name 为空"); break; }
        if (!node) { CmdReply("flag %s : %s", g_scriptArgs[0], ScriptFlagLastError()); break; }
        const int rf = ScriptFlagWrite(node, (int)c.a1);
        CmdReply("flag %s -> %d : %s", g_scriptArgs[0], (int)c.a1,
                 rf == 1 ? "ok" : ScriptFlagLastError());
        break;
    }
    case 41: {  // nodewrite: a1=节点 a2=写入值 a3=mode(0=覆盖 1=置bit0 2=清bit0)
        const uintptr_t node = (uintptr_t)(intptr_t)c.a1;
        const int rw = ScriptNodeWrite(node, (uint32_t)c.a2, (int)c.a3);
        CmdReply("node %08X mode=%d -> %s", (unsigned)node, (int)c.a3,
                 rw == 1 ? "ok" : ScriptFlagLastError());
        break;
    }
    default:
        CmdReply("unknown fn=%d", c.fn);
        break;
    }
}

// ---- HTTP 小工具 ----
int StrToI(const char* s) { return s ? atoi(s) : 0; }

// 从 query 里取参数：?a=1&b=2
bool GetParam(const char* q, const char* key, char* out, int n) {
    if (!q || !key) return false;
    char pat[32];
    _snprintf_s(pat, sizeof(pat), _TRUNCATE, "%s=", key);
    const char* p = strstr(q, pat);
    if (!p) return false;
    p += strlen(pat);
    int i = 0;
    while (p[i] && p[i] != '&' && i < n - 1) { out[i] = p[i]; ++i; }
    out[i] = 0;
    return true;
}
int GetParamInt(const char* q, const char* key, int def) {
    char b[32];
    if (!GetParam(q, key, b, sizeof(b))) return def;
    return (int)strtoul(b, nullptr, 0);   // atoi 不认 0x 前缀（左下角惨案真根因）；base=0 同时支持十/十六进制
}

// %xx 与 + 解码（脚本动作参数里常带 "<This Player>" 这类尖括号）
void URLDecode(const char* in, char* out, int n) {
    int i = 0, o = 0;
    while (in && in[i] && o < n - 1) {
        if (in[i] == '%' && in[i + 1] && in[i + 2]) {
            char h[3] = { in[i + 1], in[i + 2], 0 };
            out[o++] = (char)strtoul(h, nullptr, 16);
            i += 3;
        } else if (in[i] == '+') {
            out[o++] = ' ';
            ++i;
        } else {
            out[o++] = in[i++];
        }
    }
    out[o] = 0;
}

// /status?kind= 名字 → US_* 枚举；不认识返回 -1（调用方回退按数字解析）
int StatusKindFromName(const char* s) {
    if (!s || !s[0]) return -1;
    if (!_stricmp(s, "ironcurtain") || !_stricmp(s, "iron")) return US_IRONCURTAIN;
    if (!_stricmp(s, "invulnerable") || !_stricmp(s, "invul")) return US_INVULNERABLE;
    if (!_stricmp(s, "speedup"))  return US_SPEEDUP;
    if (!_stricmp(s, "slow"))     return US_SLOW;
    if (!_stricmp(s, "brittle"))  return US_BRITTLE;
    if (!_stricmp(s, "damageup")) return US_DAMAGEUP;
    return -1;
}

// 把命令投递给渲染线程并等结果
bool PostAndWaitN(int fn, const int* args, int na, char* out, int n) {
    if (InterlockedCompareExchange(&g_cmd.state, 1, 0) != 0) {
        _snprintf_s(out, n, _TRUNCATE, "busy"); return false;
    }
    g_cmd.fn = fn;
    g_cmd.a1 = na > 0 ? args[0] : 0;
    g_cmd.a2 = na > 1 ? args[1] : 0;
    g_cmd.a3 = na > 2 ? args[2] : 0;
    g_cmd.a4 = na > 3 ? args[3] : 0;
    g_cmd.a5 = na > 4 ? args[4] : 0;
    g_cmd.a6 = na > 5 ? args[5] : 0;
    g_cmd.out[0] = 0;
    for (int i = 0; i < kCmdWaitMs / 10; ++i) {
        if (g_cmd.state == 2) {
            _snprintf_s(out, n, _TRUNCATE, "%s", g_cmd.out);
            InterlockedExchange(&g_cmd.state, 0);
            return true;
        }
        Sleep(10);
    }
    InterlockedExchange(&g_cmd.state, 0);
    _snprintf_s(out, n, _TRUNCATE,
                "timeout: 渲染线程 2.5s 内没取命令。查 GET /render —— tick/endsceneAgoMs 都该在 50ms 内；"
                "两个都停着 = 游戏失焦暂停渲染，或 detour 没被调用\n");
    return false;
}

void HttpSend(SOCKET c, const char* body, int len) {
    char hdr[160];
    int hn = _snprintf_s(hdr, sizeof(hdr), _TRUNCATE,
                         "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                         "Content-Length: %d\r\nConnection: close\r\n\r\n", len);
    send(c, hdr, hn, 0);
    if (len > 0) send(c, body, len, 0);
}

// ---- 脚本变量表：dump 与单点查询的辅助 ----
// 表是 ScriptEngine 里的 std::map，遍历纯读内存，不碰游戏状态，可以在 HTTP 线程跑。
struct TblDumpCtx {
    char*  buf;
    size_t cap;
    size_t len;
    int    n;
};

static bool TblDumpFn(const ScriptNodeInfo& nd, void* ctx) {
    TblDumpCtx* d = (TblDumpCtx*)ctx;
    if (d->len + 160 >= d->cap) return false;
    const int w = _snprintf_s(d->buf + d->len, d->cap - d->len, _TRUNCATE,
                              "#%08X scope=%08X hash=%08X raw=%08X bool=%d\n",
                              (unsigned)nd.addr, nd.scope, nd.hash, nd.value,
                              (nd.value & 0xFF) ? 1 : 0);
    if (w > 0) d->len += (size_t)w;
    ++d->n;
    return true;
}

// 简易 URL 解码（只处理 %XX 与 '+'），够查 flag 名用
static void UrlDecode(char* s) {
    char* o = s;
    for (const char* p = s; *p; ++p) {
        if (*p == '+') { *o++ = ' '; continue; }
        if (*p == '%' && p[1] && p[2]) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(p[1]), lo = hex(p[2]);
            if (hi >= 0 && lo >= 0) { *o++ = (char)(hi * 16 + lo); p += 2; continue; }
        }
        *o++ = *p;
    }
    *o = 0;
}

// ---- 请求处理 ----
void Handle(SOCKET c, char* req) {
    // 取方法与路径
    char method[16] = { 0 }, path[512] = { 0 }, query[512] = { 0 };
    sscanf_s(req, "%15s %511s", method, (unsigned)sizeof(method), path, (unsigned)sizeof(path));
    char* q = strchr(path, '?');
    if (q) { _snprintf_s(query, sizeof(query), _TRUNCATE, "%s", q + 1); *q = 0; }

    static char out[4096];
    out[0] = 0;

    if (strcmp(path, "/ping") == 0) {
        HttpSend(c, "pong", 4);
        return;
    }
    // /ui            读面板状态（是否显示 / 呼出键 / 输入是否被拦）
    // /ui?on=1|0     显示 / 隐藏面板（等价于按呼出键）
    //
    // 用途：热重载后 g_cfg.visible 回到默认（隐藏），键盘上又没有呼出键时，
    // 靠它把面板叫回来，不必再退游戏。写的是本模块自己的配置，不碰引擎状态。
    if (strcmp(path, "/ui") == 0) {
        const char* on = strstr(query, "on=");
        if (on) {
            const int v = (on[3] == '1') ? 1 : 0;
            if (v) g_cfg.visible = true;
            else   g_cfg.visible = false;
        }
        // scale=：UI 附加缩放（实际倍率 = 系统 DPI × 此值）。越界直接忽略，
        //   免得把界面调到看不见、键盘上又摸不回来；
        //   RenderOverlay 在 250ms 稳定后重建字体，所以这里改完不会立刻生效。
        const char* scv = strstr(query, "scale=");
        if (scv) {
            const float v = (float)atof(scv + 6);
            if (v >= 0.6f && v <= 3.0f) g_cfg.scale = v;
        }
        char vkName[64] = { 0 };
        OverlayToggleKeyName(vkName, (int)sizeof(vkName));
        _snprintf_s(out, sizeof(out), _TRUNCATE,
                    "visible=%d\ntoggle=%s\nblockInput=%d\nscale=%.2f\n",
                    g_cfg.visible ? 1 : 0, vkName,
                    g_cfg.blockInput ? 1 : 0, g_cfg.scale);
        HttpSend(c, out, (int)strlen(out));
        return;
    }
    // /render        渲染/输入遥测：Present 命中数、ImGui 就绪、呼出键边沿、前台判定
    //
    // 与 /state 的分工：/state 要投渲染线程（会调游戏函数），渲染一停就 timeout；
    // 这里读的全是原子计数，HTTP 线程直接答——「面板画不出来」正是要查这些。
    if (strcmp(path, "/render") == 0) {
        OverlayRenderTelemetry(out, (int)sizeof(out));
        HttpSend(c, out, (int)strlen(out));
        return;
    }
    // /env           环境/版本采集：游戏 PE 头（TimeDateStamp 区分补丁）、d3d9 来源与版本、
    //                游戏目录自带代理、DXVK/dgVoodoo/ReShade/叠加层、驱动模块、显示模式。
    // 用途：同一个「Steam 1.12」在不同机器上呈现路径可能完全不同，构建判定不够用。
    if (strcmp(path, "/env") == 0) {
        static char envbuf[16384];
        EnvProbeText(envbuf, (int)sizeof(envbuf));
        HttpSend(c, envbuf, (int)strlen(envbuf));
        return;
    }
    // ---- 脚本变量表（ScriptEngine 的 flag / timer map）----
    // 精确访问：表的位置、节点布局、键比较规则都由静态定位确定，不再靠"搜哈希猜节点"。
    //   /scripttbl                        健康检查（engine 指针 / 两张表 root / 节点数 / 结构自洽）
    //   /scripttbl?dump=1[&t=timer]       列全表（作用域 / 名字哈希 / 原始值 / 真值）
    //   /scripttbl?name=<flag 名>          精确查一个（在不在表里、值、节点地址、作用域）
    if (strcmp(path, "/scripttbl") == 0) {
        static char st[24000];
        size_t w = 0;
        const char* qn = strstr(query, "name=");
        const bool dump = strstr(query, "dump=1") != nullptr;
        const bool wantTimer = strstr(query, "t=timer") != nullptr;

        if (qn) {
            char nm[192] = { 0 };
            const char* s0 = qn + 5;
            size_t i = 0;
            for (; s0[i] && s0[i] != '&' && i < sizeof(nm) - 1; ++i) nm[i] = s0[i];
            nm[i] = 0;
            UrlDecode(nm);

            const uint32_t hv = ObjNameHash(nm);
            bool isFlag = false;
            uintptr_t node = 0;
            uint32_t scope = 0;
            const bool found = ScriptTblFindByHash(hv, &isFlag, &node, &scope);
            uint32_t val = 0;
            if (found) {
                __try { val = *(const uint32_t*)(node + 0x18); }
                __except (EXCEPTION_EXECUTE_HANDLER) { val = 0; }
            }
            w += _snprintf_s(st + w, sizeof(st) - w, _TRUNCATE,
                             "name=%s\nhash=%08X\nfound=%d\ntable=%s\nnode=%08X\n"
                             "scope=%08X\nraw=%08X\nbool=%d\n",
                             nm, hv, found ? 1 : 0,
                             found ? (isFlag ? "flag" : "timer") : "-",
                             (unsigned)node, scope, val,
                             (val & 0xFF) ? 1 : 0);
        } else if (dump) {
            TblDumpCtx d{ st, sizeof(st), 0, 0 };
            w += _snprintf_s(st + w, sizeof(st) - w, _TRUNCATE, "table=%s\n",
                             wantTimer ? "timer" : "flag");
            ScriptTblEnum(!wantTimer, TblDumpFn, &d);
            w = d.len > w ? d.len : w;
            if (w + 64 < sizeof(st))
                w += _snprintf_s(st + w, sizeof(st) - w, _TRUNCATE, "total=%d\n", d.n);
        } else {
            ScriptTblHealth hc;
            ScriptTblCheck(&hc);
            w += _snprintf_s(st + w, sizeof(st) - w, _TRUNCATE,
                             "ready=%d\nengine=%08X\nflagRoot=%08X\nflagCount=%d\n"
                             "timerRoot=%08X\ntimerCount=%d\nbadParent=%d\nunsorted=%d\nnScopes=%d\n"
                             "flagOff=%05X\ntimerOff=%05X\nlocate=%d\n",
                             hc.ready ? 1 : 0, hc.engine, hc.flagRoot, hc.flagCount,
                             hc.timerRoot, hc.timerCount, hc.badParent, hc.unsorted,
                             hc.nScopes, ScriptTblFlagOff(), ScriptTblTimerOff(),
                             ScriptTblLocateHow());
            for (int i = 0; i < hc.nScopes && w + 32 < sizeof(st); ++i)
                w += _snprintf_s(st + w, sizeof(st) - w, _TRUNCATE,
                                 "scope[%d]=%08X\n", i, hc.flags[i]);
        }
        HttpSend(c, st, (int)w);
        return;
    }
    // ---- 热重载：卸载自身（下一帧拆卸并自卸载；随后可重新编译 + 重新注入）----
    if (strcmp(path, "/unload") == 0) {
        const char* msg = "accepted: unload runs inside the next frame; this instance will disappear\n";
        HttpSend(c, msg, (int)strlen(msg));
        RequestUnload();
        return;
    }
    if (strcmp(path, "/state") == 0 || strcmp(path, "/diag") == 0) {
        // 诊断里会调用游戏函数（模板查找）→ 必须投到渲染线程执行
        int a[1] = { 0 };
        char r[4096] = { 0 };
        PostAndWaitN(1, a, 0, r, sizeof(r));
        HttpSend(c, r, (int)strlen(r));
        return;
    }
    // ---- 落点查询（只读；但要调游戏换算函数 0x1ED4A0 → 投渲染线程）----
    if (strcmp(path, "/view") == 0 || strcmp(path, "/cursor") == 0 ||
        strcmp(path, "/selected_pos") == 0 || strcmp(path, "/spot") == 0) {
        const int kind = (strcmp(path, "/view") == 0) ? 0
                       : (strcmp(path, "/selected_pos") == 0) ? 1
                       : (strcmp(path, "/cursor") == 0) ? 2 : 3;
        int a[1] = { kind };
        char r[320] = { 0 };
        PostAndWaitN(23, a, 1, r, sizeof(r));
        HttpSend(c, r, (int)strlen(r));
        return;
    }
    // 预设增援（J）的当前配置：只读文件，不碰游戏对象
    if (strcmp(path, "/preset") == 0) {
        uint32_t h = 0; int cnt = 0; const char* id = nullptr;
        SummonPresetGet(&h, &cnt, &id);
        const char* nm = UnitNameByHash(h);
        const int len = _snprintf_s(out, sizeof(out), _TRUNCATE,
                                    "preset hash=0x%08X count=%d id=%s cn=%s\n",
                                    h, cnt, (id && *id) ? id : "?", nm ? nm : "?");
        HttpSend(c, out, len > 0 ? len : 0);
        return;
    }
    if (strcmp(path, "/log") == 0) {
        int n = GetParamInt(query, "n", 40);
        int len = OverlayLogDump(out, sizeof(out), n);
        HttpSend(c, out, len);
        return;
    }
    if (strcmp(path, "/help") == 0) {
        const char* h =
            "== 只读（HTTP 线程直接答）==\n"
            "GET  /ping\n"
            "GET  /ui[?on=1|0]              面板显隐状态 / 显示或隐藏（等价按呼出键；热重载后用它叫回面板）\n"
            "GET  /render                   渲染/输入遥测（Present 命中数、ImGui 就绪、呼出键边沿、前台判定）\n"
            "GET  /env                      环境/版本采集（PE 时间戳、d3d9 来源与版本、本地代理、DXVK/叠加层、驱动模块）\n"
            "GET  /state | /diag            状态+符号+相机+落点+选中单位结构\n"
            "GET  /log?n=40                 输出记录尾部\n"
            "GET  /read?addr=0x..&n=128     内存十六进制转储（RE 用）\n"
            "GET  /peek?addr=0x..&type=u32  单值读取 type=u32|f32|u8|u16|ptr\n"
            "GET  /resolve?hash=0x..        对象类型哈希 -> 模板指针\n"
            "== 脑机接口（MCP 用，只读）==\n"
            "GET  /snapshot[?fresh=1&vtab=0x..]  战场快照 JSON（资金/我方/敌方单位数+构成/选中/扫描统计）\n"
            "GET  /objects?q=&owner=&cls=&cat=&limit=40  活体对象列表（带 Thing/AI 地址/坐标/血量，MCP 感知层）\n"
            "GET  /obj?addr=0x..             单个对象详情（addr = Thing 地址，见 /objects）\n"
            "== 战役目标（卡进度时用）==\n"
            "GET  /objectives               扫一次脚本节点 -> 自动识别关卡 + 列出目标/完成路径/依赖状态\n"
            "POST /objdone?i=&p=            完成第 i 个目标的第 p 条路径（省略 p = 选实体条件最少的那条）\n"
            "POST /flag?name=&on=1|0        按名字拨任意脚本 flag（键 = FNV-1(名字)，自动匹配作用域）\n"
            "GET  /objdbg                   目标表解析结果（排查用）\n"
            "GET  /flagdbg[?name=][&all=1]  某个依赖的全部内存候选（树指针/作用域/值/区域类型）\n"
            "GET  /scripttbl[?dump=1][&t=timer][&name=]  脚本变量表：健康检查 / 全表 dump / 单点精确查\n"
            "POST /flagmk?name=[&on=1|0]   让引擎给本局还没有的 flag 建表项（on=-1 只建不写）\n"
            "GET  /flageng?name=<名字>     用引擎自己的 GetFlag 读一次，与我们的表查找对照（判是不是读错）\n"
            "GET  /enemy                    仅敌方归属的明细\n"
            "GET  /units?q=&side=&cls=&limit=  单位目录检索（名字/模板名/哈希）\n"
            "GET  /ai/status                脑机接口状态 JSON\n"
            "POST /ai/set?on=0|1            兼容保留（已无闸门：开关不再拦截任何请求）\n"
            "== 落点查询（只读；要调游戏换算函数，投渲染线程）==\n"
            "GET  /view                     视野中心世界坐标（屏幕正中看出去的地面点，含地形高度）\n"
            "GET  /cursor                   鼠标光标处世界坐标（窗口失焦时停在旧值，远程操作别用）\n"
            "GET  /selected_pos             当前选中单位的世界坐标\n"
            "GET  /spot                     按「落点来源」设置自动挑一个可用落点（带 water 标记）\n"
            "== 变更（投递到渲染线程=游戏主线程）==\n"
            "POST /copy | /wnb | /mcv       复制选中 / 预设增援（数量见设置）/ 基地车\n"
            "POST /capture | /kill | /rank  收编 / 摧毁选中 / 满级\n"
            "POST /speed?mode=0..3          超速/慢速/定住/恢复（或 value=0..1000 按值设置速度）\n"
            "POST /health?mode=0..2         无敌/残血/恢复\n"
            "POST /status?kind=&on=&sec=    单位状态：kind=ironcurtain(缺省)|invulnerable|speedup|slow|brittle|damageup\n"
            "                               （也认 0..5 数字；kind=reset 撤销全部状态+速度/血量还原）\n"
            "                               on=1 施加(默认) / 0 解除；sec=时长秒（默认 60）\n"
            "POST /summon?hash=0x..&count=N[&owner=索引][&place=view|selection|cursor|auto][&x=&y=&z=]\n"
            "                                按哈希召唤（owner 见 /snapshot）。落点：place 指定来源，\n"
            "                                auto = 按我方建筑自动选点（建造圈内、不重叠、不落水、\n"
            "                                引擎判定通过）；或给 x/y/z 指定坐标；都不给则按「落点来源」设置。\n"
            "                                回执带实际落点\n"
            "POST /summon?pool=naval|vehicle|infantry|air|structure|any[&count=N]  按兵种随机召唤\n"
            "                                忽略 hash；回执的 hash= 是实际抽中的模板\n"
            "POST /crate?idx=N&count=N      空投箱（idx 见「箱子」页签）\n"
            "                                idx=54 海面折跃信标：投下即播折跃动画，2~5 秒后落成随机海军/空军/两栖单位（13 选 1）\n"
            "                                    可加 &kind=naval|air|amph 限定这一单的兵种（不给=全随机）\n"
            "                                idx=55 地面折跃信标：落地即随机出地面单位（2~5 秒完成）\n"
            "                                idx=56 空投仓·海·成品箱：直接投海面成品箱，不判地形\n"
            "                                idx=57 空投仓：两栖仓，按地形分套，需同层单位靠近才结算\n"
            "POST /burst?hash=0x..[&x=&y=&z=|&place=view|selection|cursor][&delay=ms]\n"
            "                                箱子即爆：创建后下一帧自动击杀（效果=死亡开火）\n"
            "POST /toggle?f=N&on=0|1        功能开关（索引见 features.h）\n"
            "POST /action?name=&a1=&a2=&a3= 执行引擎脚本动作（ExecuteAction），参数只支持名字串\n"
            "                               例：/action?name=PLAYER_GRANT_SPECIAL_POWER&a1=SpecialPower_X&a2=%3CThis%20Player%3E\n"
            "POST /grant?power=SpecialPower_X[&who=<This Player>|Player_2|<All Players>]  按内部名授予协议技能（可跨阵营/指向敌方）\n"
            "POST /upgrade?name=Upgrade_X[&mode=2]  按内部名授予 Upgrade（mode=2，默认）或 PlayerTech（mode=1），不走脚本层\n"
            "POST /allclearance              一键授予当前阵营全部许可等级（Upgrade_*Tech* / RANK*），换关需重来\n"
            "POST /power?power=SpecialPower_X[&state=Available|Disabled|Hidden][&who=..]  设技能栏按钮状态\n"
            "GET  /grant?list=1[&from=0&n=40]            协议目录分页（官方中文名 + 阵营 + 内部名）\n"
            "POST /lua?rva=0x..&a1=&a2=&a3=  按 RVA 直调引擎 Lua C 函数（只支持名字串参数）\n"
            "POST /freebuild?on=0|1         免费建造\n"
            "POST /poke?addr=0x..&type=u32&val=0x..   写内存（RE 用）\n"
            "POST /call?rva=0x..&cc=fc|cdecl&a0=..&a1=..&a2=..  按 RVA 调函数\n"
            "POST /aicall?fn=0xVA&this=0x..&a0=&a1=&a2=&na=0..3  正统 thiscall 调用（na=栈参数量必须精确，P2 指挥实验）\n"
            "POST /order?unit=0x..&act=attack&target=0x..   指挥单位：攻击目标（Thing 地址）\n"
            "            |act=move&x=&y=&z=                  指挥单位：走向世界坐标\n"
            "GET  /scratch?x=&y=&z=[&idx=0|1]  Coord3D 传参缓冲，回地址\n"
            "GET  /sbuf?s=文本[&idx=0..7]      C 字符串传参缓冲（intern 用），回地址\n"
            "GET  /probe                      技能按钮锁定探针（hook 0xA7E9AB，只读）\n"
            "GET  /buildprobe[?reset=1]       建造页询问记录（0x43EA70 桩遥测：UI 问过哪些模板 → 「当前列表」快照）\n"
            "GET  /buildext                   战役建造页补全扩展建筑：状态 + 建造者类 CommandSet 摘要\n"
            "                                 开关 f=0x1D；打开后构建建造页时自动把战役版换成扩展完整版\n"
            "GET  /extkey                     扩展模式列表（f=0x1F）：进入/已换/判不出归属 计数 + 最近映射\n"
            "GET  /canprobe[?hash=0x..]       建造按钮第二道门取证：门返回值 + esi 的 +470/+471 标志字节\n"
            "GET  /toggle?f=0x1B&on=0|1        f=0x1B 移除科技锁定（0x43EA70 对本机玩家恒「可用」→ 建造页黑锁解锁）\n"
            "                                  f=0x1A 忽略建造前置科技（0x4451F0 恒真；对 0x445250 的灰按钮同样有效）\n"
            "                                  f=0x1D 补全扩展建筑（换 cs 句柄；Steam 专用，默认关，与 0x1F 同时开会互相抵消）\n"
            "                                  f=0x1E 已下线（原「判定层强行放行」：三套实现均会崩或被秒取消；\n"
            "                                         现两条站点不安装，扩展条目灰/亮由引擎科技链自己决定）\n"
            "                                  f=0x1F 扩展模式列表（查表前换 cs key，24 组配对含 8 处生产建筑；默认开）\n"
            "                                  f=0x20 f=0x1F 的范围：0=只对本机玩家 1=全场（含 AI）\n"
            "GET  /unlock?on=0|1              协议技能免「该阵营基地」前置（0x83B740 恒真）\n"
            "GET  /buildable?x=&y=&z=&hash=0x..[&angle=&opts=0x..]  建筑落点可建性（直调游戏判定）\n"
            "GET  /place?hash=0x..           自动落点推荐（几何打分 + 引擎校验，不召唤）\n"
            "GET  /postproc?on=0|1          创建后处理链开关（让召唤物登记进玩家体系）\n"
            "POST /postproc?obj=0x..[&team=0x..&a=1&b=1]  对单个对象手动跑后处理（验证用）\n"
            "  ↳ 变更类请求可加 &ai=1：仅作遥测计数；接口恒开放（无闸门）\n"
            "== 热重载 ==\n"
            "POST /unload                   卸载自身（下一帧拆卸并 FreeLibrary，端口随之释放）\n"
            "                               随后 injector.exe --unload 验证 + 重编译 + 重新注入\n";
        HttpSend(c, h, (int)strlen(h));
        return;
    }
    // ---- 只读 RE：/read ----
    if (strcmp(path, "/campaign") == 0) {
        // 战役神州协议：?on=1|0 开关保护，?act=apply 一键切神州协议树，不带参返回状态
        char act[32] = { 0 }, onv[16] = { 0 }, msg[512] = { 0 };
        if (GetParam(query, "on", onv, sizeof(onv))) {
            ra3::SetCampaignCelestial(atoi(onv) != 0);
        }
        if (GetParam(query, "act", act, sizeof(act)) && strcmp(act, "apply") == 0) {
            ra3::CampaignCelestialApply(msg, sizeof(msg));
        } else {
            ra3::CampaignCelestialStatus(msg, sizeof(msg));
        }
        int w = _snprintf_s(out, sizeof(out), _TRUNCATE, "%s\n", msg);
        HttpSend(c, out, w);
        return;
    }
    if (strcmp(path, "/luaglobal") == 0) {
        // 保护调用或探测 Lua 全局函数：?fn=toggleUI&a1=_cor[&a2=..&a3=..&inspect=1]
        char raw[128], fnName[128] = { 0 }, a1[128] = { 0 }, a2[128] = { 0 }, a3[128] = { 0 };
        if (GetParam(query, "fn", raw, sizeof(raw))) URLDecode(raw, fnName, sizeof(fnName));
        if (GetParam(query, "a1", raw, sizeof(raw))) URLDecode(raw, a1, sizeof(a1));
        if (GetParam(query, "a2", raw, sizeof(raw))) URLDecode(raw, a2, sizeof(a2));
        if (GetParam(query, "a3", raw, sizeof(raw))) URLDecode(raw, a3, sizeof(a3));
        const bool inspect = GetParamInt(query, "inspect", 0) != 0;
        char msg[512] = { 0 };
        ra3::LuaCallGlobal(fnName, a1[0] ? a1 : nullptr, a2[0] ? a2 : nullptr,
                           a3[0] ? a3 : nullptr, inspect, msg, sizeof(msg));
        int w = _snprintf_s(out, sizeof(out), _TRUNCATE, "%s\n", msg);
        HttpSend(c, out, w);
        return;
    }
    if (strcmp(path, "/read") == 0 || strcmp(path, "/hex") == 0) {
        char ab[32] = { 0 };
        GetParam(query, "addr", ab, sizeof(ab));
        uintptr_t at = (uintptr_t)strtoul(ab, nullptr, 0);
        int n = GetParamInt(query, "n", 64);
        if (n < 16) n = 16; if (n > 256) n = 256;
        int w = 0;
        for (int off = 0; off < n; off += 16) {
            unsigned char b[16] = { 0 };
            bool ok = RdBytes(at + off, b, 16);
            w += _snprintf_s(out + w, sizeof(out) - w, _TRUNCATE, "%08X: ", (unsigned)(at + off));
            for (int i = 0; i < 16; ++i)
                w += _snprintf_s(out + w, sizeof(out) - w, _TRUNCATE, "%02X ", b[i]);
            w += _snprintf_s(out + w, sizeof(out) - w, _TRUNCATE, " |");
            for (int i = 0; i < 16; ++i) {
                char ch = (b[i] >= 32 && b[i] < 127) ? (char)b[i] : '.';
                w += _snprintf_s(out + w, sizeof(out) - w, _TRUNCATE, "%c", ch);
            }
            w += _snprintf_s(out + w, sizeof(out) - w, _TRUNCATE, "|%s\n", ok ? "" : " <unreadable>");
            if (w >= (int)sizeof(out) - 96) break;
        }
        HttpSend(c, out, w);
        return;
    }
    // ---- 只读 RE：/peek ----
    // 真弹药（WeaponContainer → 武器槽 → 武器条目）读/写。
    //   GET|POST /ammo?addr=<Thing 地址>[&fill=1]
    //   返回激活槽的条目地址与当前弹药；fill=1 按"见过的满值"立即补一次，
    //   grant=1 把该 Thing 登记为常驻目标（开关打开时由 overlay 持续补弹，取消选中也保持）。
    //   结构与偏移见 actions.h「无限弹药」段（2026-10-20 实测）。
    if (strcmp(path, "/ammo") == 0) {
        char ab[32] = { 0 };
        GetParam(query, "addr", ab, sizeof(ab));
        const uintptr_t th = (uintptr_t)strtoul(ab, nullptr, 0);
        uintptr_t ents[12] = { 0 };
        uint32_t ammo[12] = { 0 };
        int n = AmmoQuery(th, ents, ammo, 12);
        int filled = 0;
        const int granted = GetParamInt(query, "grant", 0) > 0 ? AmmoAddThing(th) : 0;
        if (GetParamInt(query, "fill", 0) > 0 && n > 0) {
            filled = AmmoFill(th, nullptr, 0);
            if (filled > 0) n = AmmoQuery(th, ents, ammo, 12);
        }
        char line[640];
        _snprintf_s(line, sizeof(line), _TRUNCATE,
                    "thing=%08X entries=%d filled=%d granted=%d targets=%d",
                    (unsigned)th, n, filled, granted, AmmoTargetCount());
        for (int i = 0; i < n && i < 12; ++i) {
            const size_t used = strlen(line);
            if (used + 40 >= sizeof(line)) break;
            _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                        " e%d=%08X:%u", i, (unsigned)ents[i], ammo[i]);
        }
        // ⚠ 这里必须用 HttpSend 直接回：CmdReply 是渲染线程命令回执（写 g_cmd.out，
        //   由 PostAndWaitN 取走），在 Handle 里调它会静默落到末尾 404。
        HttpSend(c, line, (int)strlen(line));
        return;
    }
    if (strcmp(path, "/peek") == 0) {
        char ab[32] = { 0 }, tb[16] = { 0 };
        GetParam(query, "addr", ab, sizeof(ab));
        GetParam(query, "type", tb, sizeof(tb));
        uintptr_t at = (uintptr_t)strtoul(ab, nullptr, 0);
        char line[160];
        if (tb[0] == 'f') {
            float fv = 0; bool ok = RdBytes(at, &fv, 4);
            _snprintf_s(line, sizeof(line), _TRUNCATE, "%08X f32 = %.6g %s", (unsigned)at, fv, ok ? "" : "(unreadable)");
        } else if (tb[0] == 'u' && tb[1] == '8') {
            unsigned char v = 0; RdBytes(at, &v, 1);
            _snprintf_s(line, sizeof(line), _TRUNCATE, "%08X u8 = %u (0x%02X)", (unsigned)at, v, v);
        } else if (tb[0] == 'u' && tb[1] == '1') {
            unsigned short v = 0; RdBytes(at, &v, 2);
            _snprintf_s(line, sizeof(line), _TRUNCATE, "%08X u16 = %u (0x%04X)", (unsigned)at, v, v);
        } else {
            uint32_t v = 0; bool ok = RdBytes(at, &v, 4);
            if (tb[0] == 'p') {
                uint32_t dv = 0; bool ok2 = ok && v && RdBytes(v, &dv, 4);
                _snprintf_s(line, sizeof(line), _TRUNCATE, "%08X ptr = %08X -> [%08X] = %08X %s",
                            (unsigned)at, v, v, dv, ok2 ? "" : "(bad)");
            } else {
                _snprintf_s(line, sizeof(line), _TRUNCATE, "%08X u32 = %u (0x%08X) %s", (unsigned)at, v, v, ok ? "" : "(unreadable)");
            }
        }
        HttpSend(c, line, (int)strlen(line));
        return;
    }
    // ---- 只读 RE：/resolve ----
    if (strcmp(path, "/resolve") == 0) {
        char hb[24] = { 0 };
        GetParam(query, "hash", hb, sizeof(hb));
        uint32_t hash = (uint32_t)strtoul(hb, nullptr, 0);
        int a[1] = { (int)hash };
        char line[128] = { 0 };
        PostAndWaitN(2, a, 1, line, sizeof(line));
        HttpSend(c, line, (int)strlen(line));
        return;
    }
    // ---- 战场快照（只读；MCP 的"眼睛"）----
    if (strcmp(path, "/snapshot") == 0 || strcmp(path, "/enemy") == 0) {
        static char big[24576];
        const bool enemyOnly = (strcmp(path, "/enemy") == 0);
        char vb[24] = { 0 };
        if (GetParam(query, "vtab", vb, sizeof(vb)))          // 手动钉 Thing vtable（热修）
            SetThingVtOverride((uint32_t)strtoul(vb, nullptr, 0));
        if (GetParamInt(query, "fresh", 0)) BattlefieldInvalidate();
        const int len = BuildSnapshot(big, sizeof(big), enemyOnly);
        if (GetParamInt(query, "ai", 0)) AiLogLine("GET %s -> %s", path, g_aiOpen ? "ok" : "ok(gate-off)");
        HttpSend(c, big, len);
        return;
    }
    // ---- 活体对象列表（带地址！MCP 自动感知：找谁、在哪、多少血、AI 指针）----
    // GET /objects?q=名字/哈希前缀&owner=索引&cls=&cat=&limit=40&fresh=1
    if (strcmp(path, "/objects") == 0) {
        static char ob[24576];
        char q[64] = { 0 };
        GetParam(query, "q", q, sizeof(q));
        const int ownerIdx = GetParamInt(query, "owner", -1);
        const int clsF     = GetParamInt(query, "cls", -1);
        const int catF     = GetParamInt(query, "cat", -1);
        int limit          = GetParamInt(query, "limit", 40);
        if (limit < 1) limit = 1;
        if (limit > 100) limit = 100;
        const bool fresh = GetParamInt(query, "fresh", 0) != 0;
        static ra3::BattleLiveObj objs[104];
        const int n = ra3::ScanLiveObjects(objs, limit, q, ownerIdx, clsF, catF, fresh);
        int w = _snprintf_s(ob, sizeof(ob), _TRUNCATE, "{\"count\":%d,\"objects\":[", n);
        for (int i = 0; i < n && w < (int)sizeof(ob) - 320; ++i) {
            const ra3::BattleLiveObj& o = objs[i];
            char nm[96];
            JsonEsc(nm, sizeof(nm), o.name ? o.name : "?");
            static const char* const kCat[] = { "unit", "struct", "other" };
            w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                "%s{\"thing\":\"0x%08X\",\"ai\":\"0x%08X\",\"hash\":\"0x%08X\",\"name\":\"%s\","
                "\"side\":\"%s\",\"cls\":\"%s\",\"cat\":\"%s\",\"owner\":%d,\"local\":%d,"
                "\"x\":%.1f,\"y\":%.1f,\"z\":%.1f,\"hp\":%.0f,\"hpMax\":%.0f}",
                i ? "," : "", (unsigned)o.thing, (unsigned)o.ai, o.hash, nm,
                (o.side >= 0 && o.side < ra3::B_SIDE_COUNT) ? ra3::kBattleSideNames[o.side] : "?",
                (o.cls >= 0 && o.cls < ra3::B_CLS_COUNT) ? ra3::kBattleClassNames[o.cls] : "?",
                (o.cat >= 0 && o.cat < 3) ? kCat[o.cat] : "?",
                o.ownerIdx, o.isLocal ? 1 : 0, o.x, o.y, o.z, o.hp, o.hpMax);
        }
        w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE, "]}");
        HttpSend(c, ob, w);
        return;
    }
    // ---- 单个对象详情：GET /obj?addr=0x..（addr = Thing，见 /objects 的 thing 字段）----
    if (strcmp(path, "/obj") == 0) {
        char ab[24] = { 0 };
        GetParam(query, "addr", ab, sizeof(ab));
        const uintptr_t a = (uintptr_t)strtoul(ab, nullptr, 0);
        ra3::BattleLiveObj o;
        char b[768];
        if (!a || !ra3::ObjectDetail(a, &o)) {
            const char* m = "404 不是合法对象地址（需 Thing 地址，见 /objects 的 thing 字段）";
            HttpSend(c, m, (int)strlen(m));
            return;
        }
        char nm[96];
        JsonEsc(nm, sizeof(nm), o.name ? o.name : "?");
        const int w = _snprintf_s(b, sizeof(b), _TRUNCATE,
            "{\"thing\":\"0x%08X\",\"ai\":\"0x%08X\",\"body\":\"0x%08X\",\"owner\":\"0x%08X\","
            "\"ownerIdx\":%d,\"hash\":\"0x%08X\",\"name\":\"%s\",\"side\":\"%s\",\"cls\":\"%s\","
            "\"local\":%d,\"x\":%.2f,\"y\":%.2f,\"z\":%.2f,\"hp\":%.1f,\"hpMax\":%.1f}",
            (unsigned)o.thing, (unsigned)o.ai, (unsigned)o.body, (unsigned)o.owner,
            o.ownerIdx, o.hash, nm,
            (o.side >= 0 && o.side < ra3::B_SIDE_COUNT) ? ra3::kBattleSideNames[o.side] : "?",
            (o.cls >= 0 && o.cls < ra3::B_CLS_COUNT) ? ra3::kBattleClassNames[o.cls] : "?",
            o.isLocal ? 1 : 0, o.x, o.y, o.z, o.hp, o.hpMax);
        HttpSend(c, b, w);
        return;
    }
    // ---- 单位目录检索：?q=名字/模板名/哈希&side=&cls=&limit= ----
    if (strcmp(path, "/units") == 0) {
        static char ob[16384];
        char q[64] = { 0 };
        GetParam(query, "q", q, sizeof(q));
        const int limit = GetParamInt(query, "limit", 40);
        const int sideF = GetParamInt(query, "side", -1);
        const int clsF = GetParamInt(query, "cls", -1);
        int w = 0;
        w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE, "{\"units\":[");
        int hit = 0;
        for (int i = 0; i < kBattleObjectCount && hit < limit; ++i) {
            const BattleObj& o = kBattleObjects[i];
            if (sideF >= 0 && o.side != sideF) continue;
            if (clsF >= 0 && o.cls != clsF) continue;
            if (q[0]) {
                char hex[16];
                _snprintf_s(hex, sizeof(hex), _TRUNCATE, "%08X", (unsigned)o.hash);
                if (!strstr(o.name, q) && !strstr(o.id, q) && !_strnicmp(hex, q, strlen(q)) &&
                    !_strnicmp(o.id, q, strlen(q)))
                    continue;
            }
            char nm[96], id[96];
            JsonEsc(nm, sizeof(nm), o.name);
            JsonEsc(id, sizeof(id), o.id);
            w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                             "%s{\"name\":\"%s\",\"id\":\"%s\",\"hash\":\"0x%08X\","
                             "\"side\":\"%s\",\"cls\":\"%s\"}",
                             hit ? "," : "", nm, id, (unsigned)o.hash,
                             kBattleSideNames[o.side], kBattleClassNames[o.cls]);
            ++hit;
            if (w > (int)sizeof(ob) - 256) break;
        }
        w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE, "],\"count\":%d}", hit);
        HttpSend(c, ob, w);
        return;
    }
    // ---- 创建后处理开关（不带 obj 时只切开关）----
    if (strcmp(path, "/postproc") == 0) {
        char ob[32] = { 0 };
        if (!GetParam(query, "obj", ob, sizeof(ob))) {
            const int on = GetParamInt(query, "on", -1);
            if (on >= 0) SetPostProcOn(on != 0);
            char b[192];
            int w = _snprintf_s(b, sizeof(b), _TRUNCATE,
                                "postproc=%s（召唤时自动登记） last=%s",
                                GetPostProcOn() ? "on" : "off", PostProcLastError());
            HttpSend(c, b, w);
            return;
        }
    }
    // ---- 脑机接口状态 / 开关 ----
    if (strcmp(path, "/ai/status") == 0) {
        char b[512];
        int w = _snprintf_s(b, sizeof(b), _TRUNCATE,
                            "{\"open\":%d,\"listen\":\"%s\",\"calls\":%d,\"rejects\":%d,"
                            "\"catalog\":%d}",
                            g_aiOpen ? 1 : 0,
                            g_listen != INVALID_SOCKET ? "127.0.0.1:17832" : "",
                            (int)g_aiCalls, (int)g_aiRejects, kBattleObjectCount);
        HttpSend(c, b, w);
        return;
    }
    if (strcmp(path, "/ai/set") == 0) {
        const bool on = GetParamInt(query, "on", 0) != 0;
        SetAiOpen(on);
        char b[128];
        int w = _snprintf_s(b, sizeof(b), _TRUNCATE, "ai=%s", on ? "open" : "closed");
        HttpSend(c, b, w);
        return;
    }

    // ---- 变更类：投递给渲染线程 ----
    // 已取消闸门（2026-10-16）：接口只监听 127.0.0.1，单机环境下「把 MCP 配置交给 AI」
    //   本身即视为授权。原「脑机接口开关」只拦带 ai=1 的请求（即 MCP 通道），却常被误当成
    //   能力开关，徒增"到底开没开"的困惑 → 不再拦截任何请求。
    //   ai=1 仅保留作遥测（计数 + 调用日志，见本函数末尾）。
    const bool isAi = GetParamInt(query, "ai", 0) != 0;
    int fn = 0, args[8] = { 0,0,0,0,0,0,0,0 }; int na = 0;   // 8 格余量（aicall 用到 args[5]）
    char pb[32] = { 0 }, tb[16] = { 0 }, vb[32] = { 0 };
    if (strcmp(path, "/copy") == 0)       { fn = 4; }
    else if (strcmp(path, "/wnb") == 0)   { fn = 5; }
    else if (strcmp(path, "/mcv") == 0)   { fn = 6; }
    else if (strcmp(path, "/capture") == 0) { fn = 7; }
    else if (strcmp(path, "/kill") == 0)  { fn = 8; }
    else if (strcmp(path, "/rank") == 0)  { fn = 9; }
    else if (strcmp(path, "/speed") == 0) {
        // value=NN 按绝对速度值设置（滑条值，0=定住）；只给 mode 时走原有档位
        char svb[24] = { 0 };
        if (GetParam(query, "value", svb, sizeof(svb))) {
            fn = 10; args[0] = -1; args[1] = (int)strtof(svb, nullptr); na = 2;
        } else {
            fn = 10; args[0] = GetParamInt(query, "mode", 0); na = 1;
        }
    }
    else if (strcmp(path, "/health") == 0){ fn = 11; args[0] = GetParamInt(query, "mode", 0); na = 1; }
    else if (strcmp(path, "/status") == 0) {
        // kind=名字或数字（见 StatusKindFromName，缺省 ironcurtain）；on=1 施加（默认）/ 0 解除；
        //   kind=reset 重置全部；sec=时长秒
        char kb[32] = { 0 };
        GetParam(query, "kind", kb, sizeof(kb));
        if (_stricmp(kb, "reset") == 0) { fn = 24; args[0] = -1; na = 3; }
        else {
            int kind = StatusKindFromName(kb);
            if (kind < 0) {
                const bool numeric = kb[0] >= '0' && kb[0] <= '9';
                if (kb[0] && !numeric) {   // 名字打错 → 明确拒绝（静默默认成铁幕会误操作）
                    const char* msg = "err: kind 不认识（ironcurtain|invulnerable|speedup|slow|"
                                      "brittle|damageup|reset，或 0..5 数字）";
                    HttpSend(c, msg, (int)strlen(msg));
                    return;
                }
                kind = kb[0] ? GetParamInt(query, "kind", 0) : US_IRONCURTAIN;
            }
            if (kind < 0 || kind >= US_COUNT) {
                const char* msg = "err: kind 越界（0..5）";
                HttpSend(c, msg, (int)strlen(msg));
                return;
            }
            fn = 24;
            args[0] = kind;
            args[1] = GetParamInt(query, "on", 1) ? 1 : 0;
            args[2] = GetParamInt(query, "sec", 60);
            na = 3;
        }
    }
    else if (strcmp(path, "/summon") == 0){
        fn = 12;
        char hb[24] = { 0 }, ob[16] = { 0 };
        GetParam(query, "hash", hb, sizeof(hb));
        args[0] = (int)strtoul(hb, nullptr, 0);
        args[1] = GetParamInt(query, "count", 1);
        // pool=<兵种>：忽略 hash，从单位表按兵种随机抽一个（naval|vehicle|infantry|air|structure|any）。
        // 与「地面折跃信标」同为投下即出，但兵种可控 —— 海面随机单位就用 pool=naval。
        char poolb[24] = { 0 };
        if (GetParam(query, "pool", poolb, sizeof(poolb))) {
            const uint32_t ph = ra3::RandomUnitHash(poolb);
            if (!ph) {
                const char* m = "400 pool 无可用条目或名字不认识"
                                "（naval|vehicle|infantry|air|structure|any）";
                HttpSend(c, m, (int)strlen(m));
                return;
            }
            args[0] = (int)ph;
        }
        // kind=naval|air|amph：只对海面折跃信标（0x38C0BC4A）生效 —— 限定这一单的兵种，取用即清
        char kindb[16] = { 0 };
        if (GetParam(query, "kind", kindb, sizeof(kindb)) &&
            (uint32_t)args[0] == 0x38C0BC4Au)
            SetSeaBeaconKind(kindb);
        // owner=<玩家索引> → 给该方召唤（缺省/0 = 本地玩家）。索引见 /snapshot 的 owners[].idx
        int teamOv = 0;
        if (GetParam(query, "owner", ob, sizeof(ob))) {
            const int idx = atoi(ob);
            if (idx > 0) {
                const uintptr_t t = FindTeamByIdx(idx);
                if (!t) {
                    const char* m = "404 找不到该玩家索引（先看 /snapshot 的 owners[].idx）";
                    HttpSend(c, m, (int)strlen(m)); return;
                }
                teamOv = (int)t;
            }
        }
        args[2] = teamOv;
        na = 3;
        // 落点来源：?place=view|selection|cursor|auto（一次性，下一单生效后清除）。
        //   不给则按 UI 的「落点来源」设置（默认视野中心）。
        char plb[16] = { 0 };
        bool autoPlace = false;
        if (GetParam(query, "place", plb, sizeof(plb))) {
            if (strcmp(plb, "auto") == 0) {
                // 自动落点：几何在 HTTP 线程算（只读样本），引擎校验与召唤一并投渲染线程。
                g_autoCandN = ra3::AutoPlaceCandidates((uint32_t)args[0], g_autoCand, 4,
                                                       g_autoDiag, sizeof(g_autoDiag));
                if (g_autoCandN <= 0) {
                    char m[352];
                    _snprintf_s(m, sizeof(m), _TRUNCATE, "409 自动落点无候选：%s", g_autoDiag);
                    HttpSend(c, m, (int)strlen(m));
                    return;
                }
                fn = 36;
                autoPlace = true;
            } else {
                const int m = (strcmp(plb, "view") == 0) ? 0
                            : (strcmp(plb, "selection") == 0 || strcmp(plb, "selected") == 0) ? 1
                            : (strcmp(plb, "cursor") == 0 || strcmp(plb, "mouse") == 0) ? 2 : -1;
                if (m >= 0) SetSummonPlace(m);
            }
        }
        // 指定落点：?x=&y=&z=（给了 x 与 y 即以坐标为准；place=auto 时忽略）
        char xb[32] = { 0 }, yb[32] = { 0 }, zb[32] = { 0 };
        if (!autoPlace && GetParam(query, "x", xb, sizeof(xb)) && GetParam(query, "y", yb, sizeof(yb))) {
            float px = strtof(xb, nullptr), py = strtof(yb, nullptr), pz = 0.0f;
            if (GetParam(query, "z", zb, sizeof(zb))) pz = strtof(zb, nullptr);
            SetSummonPosOverride(true, px, py, pz);
        }
    }
    else if (strcmp(path, "/burst") == 0) {
        // 箱子即爆：一次请求完成「按哈希创建箱子 → 下一帧校验 → 击杀」。
        //   hash  = 箱子模板哈希（必需）
        //   delay = 额外等待的毫秒数，缺省 0 = 创建后下一帧就引爆（对象初始化所需的最短间隔）
        //   落点与 /summon 共用：place=view|selection|cursor，或给 x/y/z
        fn = 25;
        char hb[24] = { 0 };
        GetParam(query, "hash", hb, sizeof(hb));
        args[0] = (int)strtoul(hb, nullptr, 0);
        args[1] = GetParamInt(query, "delay", 0);
        na = 2;
        char plb[16] = { 0 };
        if (GetParam(query, "place", plb, sizeof(plb))) {
            const int m = (strcmp(plb, "view") == 0) ? 0
                        : (strcmp(plb, "selection") == 0 || strcmp(plb, "selected") == 0) ? 1
                        : (strcmp(plb, "cursor") == 0 || strcmp(plb, "mouse") == 0) ? 2 : -1;
            if (m >= 0) SetSummonPlace(m);
        }
        char bx[32] = { 0 }, by[32] = { 0 }, bz[32] = { 0 };
        if (GetParam(query, "x", bx, sizeof(bx)) && GetParam(query, "y", by, sizeof(by))) {
            float px = strtof(bx, nullptr), py = strtof(by, nullptr), pz = 0.0f;
            if (GetParam(query, "z", bz, sizeof(bz))) pz = strtof(bz, nullptr);
            SetSummonPosOverride(true, px, py, pz);
        }
    }
    else if (strcmp(path, "/crate") == 0) {
        fn = 13; args[0] = GetParamInt(query, "idx", 0); args[1] = GetParamInt(query, "count", 1); na = 2;
        // kind=naval|air|amph：仅 idx=54（海面折跃信标）有意义
        char kb[16] = { 0 };
        if (GetParam(query, "kind", kb, sizeof(kb)) && args[0] == 54)
            SetSeaBeaconKind(kb);
    }
    else if (strcmp(path, "/toggle") == 0) {
        fn = 14; args[0] = GetParamInt(query, "f", -1); args[1] = GetParamInt(query, "on", 1); na = 2;
    }
    else if (strcmp(path, "/freebuild") == 0) {
        fn = 15; args[0] = GetParamInt(query, "on", 1); na = 1;
    }
    else if (strcmp(path, "/poke") == 0) {
        fn = 17;
        GetParam(query, "addr", pb, sizeof(pb));
        GetParam(query, "type", tb, sizeof(tb));
        GetParam(query, "val", vb, sizeof(vb));
        args[0] = (int)(uintptr_t)strtoul(pb, nullptr, 0);
        args[1] = (tb[0] == 'f') ? 1 : (tb[0] == 'u' && tb[1] == '8') ? 2 : (tb[0] == 'u' && tb[1] == '1') ? 3 : 0;
        if (args[1] == 1) { float f = (float)atof(vb); args[2] = (int)*(uint32_t*)&f; }
        else args[2] = (int)strtoul(vb, nullptr, 0);
        na = 3;
    }
    else if (strcmp(path, "/postproc") == 0) {   // 创建后处理链：?obj=0x..&team=0x..&a=1&b=1
        fn = 19;
        char ob[32] = { 0 }, tb2[32] = { 0 };
        GetParam(query, "obj", ob, sizeof(ob));
        GetParam(query, "team", tb2, sizeof(tb2));
        args[0] = (int)(uintptr_t)strtoul(tb2, nullptr, 0);
        args[1] = (int)(uintptr_t)strtoul(ob, nullptr, 0);
        args[2] = GetParamInt(query, "a", 1);
        args[3] = GetParamInt(query, "b", 1);
        na = 4;
    }
    else if (strcmp(path, "/call") == 0) {
        fn = 18;
        char rb[24] = { 0 }, cb[16] = { 0 };
        GetParam(query, "rva", rb, sizeof(rb));
        GetParam(query, "cc", cb, sizeof(cb));
        args[0] = (int)strtoul(rb, nullptr, 0);
        args[1] = (cb[0] == 'f') ? 1 : 0;
        args[2] = GetParamInt(query, "a0", 0);
        args[3] = GetParamInt(query, "a1", 0);
        args[4] = GetParamInt(query, "a2", 0);
        na = 5;
    }     else if (strcmp(path, "/aicall") == 0) {
        // P2 实验端点：正统 thiscall 调任意函数。fn 用 VA。变更类 → 渲染线程。
        // 注意：PostAndWaitN 把 args[0..] 映射到 c.a1..，故从 args[0] 开始填。
        fn = 20;
        char fb[24] = { 0 }, tb[24] = { 0 };
        GetParam(query, "fn", fb, sizeof(fb));
        GetParam(query, "this", tb, sizeof(tb));
        args[0] = (int)strtoul(fb, nullptr, 0);   // -> c.a1 = fnVA
        args[1] = (int)strtoul(tb, nullptr, 0);   // -> c.a2 = this
        args[2] = GetParamInt(query, "a0", 0);    // -> c.a3
        args[3] = GetParamInt(query, "a1", 0);    // -> c.a4
        args[4] = GetParamInt(query, "a2", 0);    // -> c.a5
        args[5] = GetParamInt(query, "na", 0);    // -> c.a6 栈参数量(0..3)，必须与被调方一致
        na = 6;
    } else if (strcmp(path, "/order") == 0) {
        // P2 指挥层：unit=单位 Thing 地址；act=attack|move|idle。
        //   attack: target=目标 Thing 地址；  move: x=&y=&z=世界坐标
        fn = 21;
        char ub[24] = { 0 }, ab[16] = { 0 }, gb2[24] = { 0 };
        GetParam(query, "unit", ub, sizeof(ub));
        GetParam(query, "act", ab, sizeof(ab));
        GetParam(query, "target", gb2, sizeof(gb2));
        args[0] = (int)strtoul(ub, nullptr, 0);                 // -> c.a1 unit
        args[1] = (strcmp(ab, "move") == 0) ? 1
                : (strcmp(ab, "idle") == 0) ? 2 : 0;            // -> c.a2 act
        args[2] = (int)strtoul(gb2, nullptr, 0);                // -> c.a3 target
        float ox = 0, oy = 0, oz = 0; char vb2[32];
        if (GetParam(query, "x", vb2, sizeof(vb2))) ox = strtof(vb2, nullptr);
        if (GetParam(query, "y", vb2, sizeof(vb2))) oy = strtof(vb2, nullptr);
        if (GetParam(query, "z", vb2, sizeof(vb2))) oz = strtof(vb2, nullptr);
        args[3] = (int)*(uint32_t*)&ox;                         // -> c.a4
        args[4] = (int)*(uint32_t*)&oy;                         // -> c.a5
        args[5] = (int)*(uint32_t*)&oz;                         // -> c.a6
        na = 6;
    } else if (strcmp(path, "/protocol") == 0) {
        fn = 22;
        char ab[24] = { 0 };
        GetParam(query, "act", ab, sizeof(ab));
        int act = 9;
        if (strcmp(ab, "points") == 0) act = 0;
        else if (strcmp(ab, "science") == 0) act = 1;
        else if (strcmp(ab, "grant") == 0) act = 2;
        else if (strcmp(ab, "all") == 0) act = 3;
        else if (strcmp(ab, "fast") == 0) act = 4;
        else if (strcmp(ab, "disable") == 0) act = 5;
        else if (strcmp(ab, "tech") == 0) act = 8;
        else if (strcmp(ab, "snap") == 0) act = 20;
        else if (strcmp(ab, "calib") == 0) act = 22;
        else if (strcmp(ab, "pscan") == 0) act = 26;
        else if (strcmp(ab, "pfilter") == 0) act = 27;
        else if (strcmp(ab, "unlock") == 0) act = 30;
        else if (strcmp(ab, "slot") == 0) act = 31;
        else if (strcmp(ab, "ui") == 0) act = 32;
        else if (strcmp(ab, "tap") == 0) act = 33;
        else if (strcmp(ab, "uireset") == 0) act = 34;
        else if (strcmp(ab, "claim") == 0) act = 40;
        else if (strcmp(ab, "owned") == 0) act = 41;
        else if (strcmp(ab, "deepsnap") == 0) act = 24;
        else if (strcmp(ab, "deepdiff") == 0) act = 25;
        else if (strcmp(ab, "heapsnap") == 0) act = 50;
        else if (strcmp(ab, "heapdiff") == 0) act = 51;
        else if (strcmp(ab, "pagediff") == 0) act = 52;
        else if (strcmp(ab, "diff") == 0) act = 21;
        args[0] = act;
        args[1] = GetParamInt(query, "n", 0);
        args[2] = GetParamInt(query, "idx", 0);
        args[3] = GetParamInt(query, "on", 1);
        na = 4;
    } else if (strcmp(path, "/action") == 0) {
        // 引擎脚本动作：name=动作名，a1..a3=名字串参数（URL 编码）
        // 例：/action?name=PLAYER_GRANT_SPECIAL_POWER&a1=SpecialPower_X&a2=%3CThis%20Player%3E
        fn = 27;
        char tmp[96];
        const char* keys[4] = { "name", "a1", "a2", "a3" };
        for (int i = 0; i < 4; ++i) {
            g_scriptArgs[i][0] = 0;
            if (GetParam(query, keys[i], tmp, sizeof(tmp)))
                URLDecode(tmp, g_scriptArgs[i], sizeof(g_scriptArgs[i]));
        }
        // mode=1：动作名按引擎串(tag4)，参数按普通 Lua 串(tag3)
        args[4] = GetParamInt(query, "mode", 0);
        if (!g_scriptArgs[0][0]) {
            const char* msg = "action: 缺 name";
            HttpSend(c, msg, (int)strlen(msg));
            return;
        }
        na = 0;
    } else if (strcmp(path, "/luatest") == 0) {
        fn = 29;
        na = 1;
    } else if (strcmp(path, "/lua") == 0) {
        // 直调引擎 Lua C 函数：rva=0x..&a1=&a2=&a3=（参数只支持名字串）
        fn = 28;
        char tmp2[96];
        const char* keys2[3] = { "a1", "a2", "a3" };
        for (int i = 0; i < 3; ++i) {
            g_scriptArgs[i][0] = 0;
            if (GetParam(query, keys2[i], tmp2, sizeof(tmp2)))
                URLDecode(tmp2, g_scriptArgs[i], sizeof(g_scriptArgs[i]));
        }
        args[0] = GetParamInt(query, "rva", 0);
        na = 1;
    } else if (strcmp(path, "/buildable") == 0) {
        // 建筑落点可建造性：x=&y=&z=&hash=&angle=&opts=
        fn = 26;
        char vb[32] = { 0 }, hb2[32] = { 0 };
        float x = 0, y = 0, z = 0, ang = 0;
        if (GetParam(query, "x", vb, sizeof(vb))) x = strtof(vb, nullptr);
        if (GetParam(query, "y", vb, sizeof(vb))) y = strtof(vb, nullptr);
        if (GetParam(query, "z", vb, sizeof(vb))) z = strtof(vb, nullptr);
        if (GetParam(query, "angle", vb, sizeof(vb))) ang = strtof(vb, nullptr);
        uint32_t hash = 0, opts = 0x1A20;
        GetParam(query, "hash", hb2, sizeof(hb2));
        hash = (uint32_t)strtoul(hb2, nullptr, 0);
        if (GetParam(query, "opts", vb, sizeof(vb))) opts = (uint32_t)strtoul(vb, nullptr, 0);
        args[0] = (int)*(uint32_t*)&x;
        args[1] = (int)*(uint32_t*)&y;
        args[2] = (int)*(uint32_t*)&z;
        args[3] = (int)hash;
        args[4] = (int)*(uint32_t*)&ang;
        args[5] = (int)opts;
        na = 6;
    } else if (strcmp(path, "/place") == 0) {
        // 自动落点推荐（只选点，不召唤）：hash=0x..（目标建筑模板哈希）
        fn = 37;
        char hb3[24] = { 0 };
        GetParam(query, "hash", hb3, sizeof(hb3));
        args[0] = (int)strtoul(hb3, nullptr, 0);
        if (!args[0]) {
            const char* m = "400 需要 hash=（目标建筑模板哈希，见 /units）";
            HttpSend(c, m, (int)strlen(m));
            return;
        }
        g_autoCandN = ra3::AutoPlaceCandidates((uint32_t)args[0], g_autoCand, 4,
                                               g_autoDiag, sizeof(g_autoDiag));
        if (g_autoCandN <= 0) {
            char m[352];
            _snprintf_s(m, sizeof(m), _TRUNCATE, "409 自动落点无候选：%s", g_autoDiag);
            HttpSend(c, m, (int)strlen(m));
            return;
        }
        na = 1;
    } else if (strcmp(path, "/aidx") == 0) {
        // 脚本动作表按名字查 id：?name=PLAYER_GRANT_SPECIAL_POWER
        fn = 31;
        char tmp5[96];
        g_scriptArgs[0][0] = 0;
        if (GetParam(query, "name", tmp5, sizeof(tmp5)))
            URLDecode(tmp5, g_scriptArgs[0], sizeof(g_scriptArgs[0]));
        na = 1;
    } else if (strcmp(path, "/grant") == 0) {
        // 按 SpecialPower 内部名授予协议技能：power=SpecialPower_X[&who=<This Player>]
        // 目录查询：?list=1[&from=0&n=40] → 官方中文名 + 内部名（来源于游戏字符串表）
        char tmp4[128];
        g_scriptArgs[0][0] = 0;
        g_scriptArgs[1][0] = 0;
        if (GetParam(query, "list", tmp4, sizeof(tmp4))) {
            fn = 32;
            if (GetParam(query, "from", tmp4, sizeof(tmp4))) lstrcpynA(g_scriptArgs[0], tmp4, (int)sizeof(g_scriptArgs[0]));
            if (GetParam(query, "n", tmp4, sizeof(tmp4)))    lstrcpynA(g_scriptArgs[1], tmp4, (int)sizeof(g_scriptArgs[1]));
        } else {
            fn = 30;
            if (GetParam(query, "power", tmp4, sizeof(tmp4)))
                URLDecode(tmp4, g_scriptArgs[0], sizeof(g_scriptArgs[0]));
            if (GetParam(query, "who", tmp4, sizeof(tmp4)))
                URLDecode(tmp4, g_scriptArgs[1], sizeof(g_scriptArgs[1]));
        }
        na = 1;
    } else if (strcmp(path, "/power") == 0) {
        // 技能栏按钮状态：power=SpecialPower_X[&state=Available|Disabled|Hidden][&who=..]
        char pb[128];
        g_scriptArgs[0][0] = 0;
        lstrcpynA(g_scriptArgs[1], "Available", (int)sizeof(g_scriptArgs[1]));
        g_scriptArgs[2][0] = 0;
        if (GetParam(query, "power", pb, sizeof(pb)))
            URLDecode(pb, g_scriptArgs[0], sizeof(g_scriptArgs[0]));
        if (GetParam(query, "state", pb, sizeof(pb)))
            lstrcpynA(g_scriptArgs[1], pb, (int)sizeof(g_scriptArgs[1]));
        if (GetParam(query, "who", pb, sizeof(pb)))
            URLDecode(pb, g_scriptArgs[2], sizeof(g_scriptArgs[2]));
        fn = 35;
        na = 1;
    } else if (strcmp(path, "/upgrade") == 0) {
        // 按名字授予 Upgrade / PlayerTech（不走脚本参数解析）：name=Upgrade_X[&mode=2]
        // mode 2 = Upgrade（默认），1 = PlayerTech。回执带 hash 与模板地址，用于区分
        // 「名字没注册」与「模板不完整/异常」。
        char ub[160];
        fn = 33;
        g_scriptArgs[0][0] = 0;
        if (GetParam(query, "name", ub, sizeof(ub)))
            URLDecode(ub, g_scriptArgs[0], sizeof(g_scriptArgs[0]));
        args[0] = GetParamInt(query, "mode", 2);
        na = 1;
    } else if (strcmp(path, "/allclearance") == 0) {
        // 一键授予四个阵营的全部许可等级 Upgrade（AlliedTech2..4 / CelestialTech_RANK1..3 /
        // Japan{Barracks,WarFactory,NavalYard}Tech2..4）。只作用于当前对局，换关需重来。
        fn = 34;
        na = 1;
        g_scriptArgs[0][0] = 0;
    } else if (strcmp(path, "/sbuf") == 0) {
        // 字符串搬运：?s=文本[&idx=0..7]，回地址。仅 RE 实验用。
        char vb[160] = { 0 };
        int idx = GetParamInt(query, "idx", 0);
        if (idx < 0) idx = 0;
        if (idx > 7) idx = 7;
        if (GetParam(query, "s", vb, sizeof(vb)))
            URLDecode(vb, g_strScratch[idx], sizeof(g_strScratch[idx]));
        else
            g_strScratch[idx][0] = 0;
        _snprintf_s(out, sizeof(out), _TRUNCATE, "sbuf[%d] @%08X = \"%s\"",
                    idx, (unsigned)(uintptr_t)g_strScratch[idx], g_strScratch[idx]);
        HttpSend(c, out, (int)strlen(out));
        return;
    } else if (strcmp(path, "/unlock") == 0) {
        // 协议技能「需要该阵营基地」解锁：?on=0|1（不带 on 则取反）
        int on = GetParamInt(query, "on", -1);
        if (on < 0) on = GetProtoUnlock() ? 0 : 1;
        const bool ok = SetProtoUnlock(on != 0);
        _snprintf_s(out, sizeof(out), _TRUNCATE, "unlock %s : %s",
                    on ? "on" : "off", ok ? "ok" : "fail（字节不符，未改动）");
        HttpSend(c, out, (int)strlen(out));
        return;
    } else if (strcmp(path, "/hpbar") == 0) {
        // 血条常显：?on=0|1（不带 on 则取反）
        int on = GetParamInt(query, "on", -1);
        if (on < 0) on = GetHealthBarAlways() ? 0 : 1;
        const bool ok = SetHealthBarAlways(on != 0);
        _snprintf_s(out, sizeof(out), _TRUNCATE, "hpbar %s : %s",
                    on ? "on" : "off", ok ? "ok" : "fail（字节不符，未改动）");
        HttpSend(c, out, (int)strlen(out));
        return;
    } else if (strcmp(path, "/probe") == 0) {
        // 只读：技能按钮「锁定」探针（hook 0xA7E9AB，只记录不改行为）
        static char pb[4096];
        size_t w = 0;
        w += _snprintf_s(pb, sizeof(pb), _TRUNCATE, "lockprobe n=%u ret=%08X\n",
                         g_lpCount, g_retLockProbe);
        for (uint32_t i = 0; i < g_lpCount && i < 64 && w + 72 < sizeof(pb); ++i) {
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  [%u] this=%08X sub=%08X p4=%08X %s%s%s\n",
                             i, g_lpBuf[i*3], g_lpBuf[i*3+1], g_lpBuf[i*3+2],
                             "", "", "");
        }
        HttpSend(c, pb, (int)strlen(pb));
        return;
    } else if (strcmp(path, "/buildprobe") == 0) {
        // ClanGate 询问记录（遥测）：UI 每画一个建造按钮都会调 0x43EA70 问
        // 「这个模板对本机玩家可不可用」，桩把 Template 指针去重记进 g_clanBuf。
        // ⇒ 这份表就是「建造页实际问过哪些模板」的快照。
        // 战役 / 扩展模式各跑一遍（先 reset）对比，就能看出扩展模式多出哪些建筑。
        if (GetParamInt(query, "reset", 0)) {
            g_clanCount = 0;
            for (int i = 0; i < 128 * 3; ++i) g_clanBuf[i] = 0;
            g_bpCount = 0;
            for (int i = 0; i < 64; ++i) g_bpBuf[i] = 0;
            g_csCount = 0;
            for (int i = 0; i < 16; ++i) g_csBuf[i] = 0;
        }
        static char pb[8192];
        size_t w = 0;
        w += _snprintf_s(pb, sizeof(pb), _TRUNCATE, "clangate n=%u | btn n=%u | cmdset n=%u\n",
                         g_clanCount, g_bpCount, g_csCount);
        // CommandSet 探针：建造页列表源头（vt+0=数量, vt+0xC(i)=第 i 个按钮定义）
        for (uint32_t i = 0; i < g_csCount && i < 16 && w + 64 < sizeof(pb); ++i) {
            const uintptr_t cs = (uintptr_t)g_csBuf[i];
            uint32_t vt = 0, f00 = 0, f04 = 0, f08 = 0, f0c = 0;
            RdBytes(cs, &vt, 4);
            RdBytes(cs + 4, &f04, 4);
            RdBytes(cs + 8, &f08, 4);
            RdBytes(cs + 12, &f0c, 4);
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  S[%u] cs=%08X vt=%08X +4=%08X +8=%08X +C=%08X\n",
                             i, (unsigned)cs, vt, f04, f08, f0c);
        }
        // 按钮对象探针（0xAB7070 入口 ecx），必须开 g_flags[0x1C] 才记录
        for (uint32_t i = 0; i < g_bpCount && i < 64 && w + 64 < sizeof(pb); ++i) {
            const uintptr_t bo = (uintptr_t)g_bpBuf[i];
            uint32_t vtpl = 0, vp = 0, b18 = 0, b10 = 0;
            RdBytes(bo, &vtpl, 4);
            RdBytes(bo + 0x10, &b10, 4);
            RdBytes(bo + 0x18, &b18, 4);
            uint32_t th = 0;
            if (b18) {
                uint32_t tag2 = 0;
                RdBytes((uintptr_t)b18 + 4, &tag2, 4);
                if (tag2 == 0x942FFF2D) RdBytes((uintptr_t)b18 + 8, &th, 4);
            }
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  B[%u] obj=%08X vt=%08X h10=%08X tpl=%08X hash=%08X prev=%08X\n",
                             i, (unsigned)bo, vtpl, b10, b18, th, vp);
        }
        for (uint32_t i = 0; i < g_clanCount && i < 128 && w + 128 < sizeof(pb); ++i) {
            const uint32_t* e = &g_clanBuf[i * 3];
            const uintptr_t tpl = (uintptr_t)e[0];
            uint32_t hash = 0, tag = 0;
            RdBytes(tpl + 4, &tag, 4);
            if (tag == 0x942FFF2D) RdBytes(tpl + 8, &hash, 4);
            char nm[64] = { 0 };
            uint32_t np = 0;
            if (RdBytes(tpl + 0x1C, &np, 4) && np) RdBytes((uintptr_t)np, nm, 40);
            for (int k = 0; k < 40 && nm[k]; ++k) {
                const unsigned char ch = (unsigned char)nm[k];
                if (ch < 32 || ch > 126) { nm[k] = 0; break; }
            }
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  C[%u] tpl=%08X hash=%08X hits=%u name=%s\n",
                             i, (unsigned)tpl, hash, e[2], nm);
        }
        HttpSend(c, pb, (int)strlen(pb));
        return;
    } else if (strcmp(path, "/flag") == 0) {
        // 战役脚本 flag：name=<flag 名>[&on=1|0]
        // 键 = FNV-1(名字)；全内存搜 {0x811C9DC5, hash} 定位，只改 value 的 bit0。
        // 扫描放在 HTTP 线程（2GB 线性扫描 1~2 秒），投到渲染线程会卡住游戏。
        char tmpfl[128] = { 0 };
        g_scriptArgs[0][0] = 0;
        if (GetParam(query, "name", tmpfl, sizeof(tmpfl)))
            URLDecode(tmpfl, g_scriptArgs[0], (int)sizeof(g_scriptArgs[0]));
        fn = 40;
        args[0] = GetParamInt(query, "on", 1);
        args[1] = (int)(intptr_t)ScriptFlagResolve(g_scriptArgs[0]);
        na = 2;
    } else if (strcmp(path, "/pmod") == 0) {
        // 取玩家身上的模块（?name=MissionObjectives）—— 任务目标模块的入口
        char tmpm[96] = { 0 };
        g_scriptArgs[0][0] = 0;
        if (GetParam(query, "name", tmpm, sizeof(tmpm)))
            URLDecode(tmpm, g_scriptArgs[0], (int)sizeof(g_scriptArgs[0]));
        fn = 43;
        na = 0;
    } else if (strcmp(path, "/flageng") == 0) {
        // 走引擎自己的 GetFlag（RVA 0x173B10）读一次，用来对照我们自己遍历表拿到的值。
        // 两者不一致 = 我们的 map 查找/偏移有问题；一致 = 引擎里就是这个值。
        char nm[160] = { 0 };
        if (GetParam(query, "name", nm, sizeof(nm))) {
            char dec[160];
            URLDecode(nm, dec, (int)sizeof(dec));
            const uint32_t eng = ScriptTblEngine();
            if (!eng) {
                HttpSend(c, "engine=0（未进对局）", 21);
                return;
            }
            typedef uint32_t* (__thiscall* GetFlag_t)(void*, const char*);
            const GetFlag_t fn = (GetFlag_t)(uintptr_t)((uintptr_t)GetModuleHandleA(nullptr) + 0x00173B10u);
            uint32_t* pv = nullptr;
            __try { pv = fn((void*)(uintptr_t)eng, dec); }
            __except (EXCEPTION_EXECUTE_HANDLER) { pv = nullptr; }
            uintptr_t mine = 0;
            bool isFlag = false;
            ScriptTblFindByHash(ObjNameHash(dec), &isFlag, &mine, nullptr);
            char b[320];
            if (!pv) {
                _snprintf_s(b, sizeof(b), _TRUNCATE,
                            "name=%s\nengine 返回空（表里没有这条）\nmine=%s%08X",
                            dec, mine ? "node=" : "无 ", (unsigned)mine);
            } else {
                uint32_t raw = 0;
                __try { raw = *pv; } __except (EXCEPTION_EXECUTE_HANDLER) { raw = 0; }
                _snprintf_s(b, sizeof(b), _TRUNCATE,
                            "name=%s\nengine value@%08X raw=%08X low=%u\n"
                            "mine node=%08X value@%08X\n一致=%s",
                            dec, (unsigned)(uintptr_t)pv, raw, raw & 0xFFu,
                            (unsigned)mine, (unsigned)(mine + 0x18),
                            (pv == (uint32_t*)(mine + 0x18)) ? "是" : "否");
            }
            HttpSend(c, b, (int)strlen(b));
            return;
        }
        HttpSend(c, "用法: /flageng?name=<flag 名>", 26);
        return;
    } else if (strcmp(path, "/flagmk") == 0) {
        // 让引擎给"本局还没出现过的 flag"建表项（内部走 map 的 get-or-create），
        // 然后默认写 1。这是"节点不存在"的根治办法：脚本没执行过 SET_FLAG 时，
        // 表里压根没这条记录，只能由引擎自己插。name=<flag 名>[&on=1|0]，on=-1 只建不写。
        char tmpmk[128] = { 0 };
        g_scriptArgs[0][0] = 0;
        if (GetParam(query, "name", tmpmk, sizeof(tmpmk)))
            URLDecode(tmpmk, g_scriptArgs[0], (int)sizeof(g_scriptArgs[0]));
        fn = 42;
        args[0] = GetParamInt(query, "on", 1);
        na = 1;
    } else if (strcmp(path, "/flagdbg") == 0) {
        // 诊断：把当前关卡每个依赖 hash 在内存里的**全部**候选列出来（树指针 / 作用域 / 值 / 上溯到的根）。
        // 用来判定「节点不存在」「日志写成功但游戏没反应」到底是脚本没写过，还是节点识别挑错了对象。
        // 真节点都挂在同一棵树上（根一致），假候选的根是散的。只读，可放 HTTP 线程。
        // ?name=<flag 名> 只看一个；?map=N 指定关卡；?all=1 展开每个候选。
        static char db[24576];
        static ScriptNodeCand cands[512];
        static int cnts[64];
        const int nMaps = ObjTableMapCount();
        int score0 = 0;
        const int mAuto = ObjDetectMap(&score0);
        const int mreq = GetParamInt(query, "map", -1);
        const int m = (mreq >= 0 && mreq < nMaps) ? mreq : mAuto;
        const bool showAll = GetParamInt(query, "all", 0) != 0;

        static char oneName[128];
        oneName[0] = 0;
        char rawName[160] = { 0 };
        if (GetParam(query, "name", rawName, sizeof(rawName) - 1))
            URLDecode(rawName, oneName, (int)sizeof(oneName));

        uint32_t hs[64];
        char kinds[64];
        const char* names[64];
        int nd = 0;
        if (oneName[0]) {
            hs[0] = ObjNameHash(oneName); kinds[0] = 'F'; names[0] = oneName; nd = 1;
        } else if (m >= 0) {
            for (int i = 0; i < ObjTableMapObjCount(m) && nd < 64; ++i) {
                const ObjItemInfo* it = ObjTableMapObj(m, i);
                for (int k = 0; k < it->pathCount && nd < 64; ++k) {
                    const ObjPathInfo* pi = ObjTablePath(it->firstPath + k);
                    if (!pi) continue;
                    for (int d = 0; d < pi->nDeps && nd < 64; ++d) {
                        const uint32_t h = ObjNameHash(pi->deps[d].name);
                        bool dup = false;
                        for (int j = 0; j < nd; ++j) if (hs[j] == h) { dup = true; break; }
                        if (dup) continue;
                        hs[nd] = h;
                        kinds[nd] = pi->deps[d].kind;
                        names[nd] = pi->deps[d].name;
                        ++nd;
                    }
                }
            }
        }
        const int nCand = ScriptNodeCandScan(hs, nd, cnts, cands, 6, 512);

        size_t w = 0;
        w += _snprintf_s(db + w, sizeof(db) - w, _TRUNCATE,
                         "deps=%d | map=%s | cands=%d | 每 hash 最多列 6 个\n",
                         nd, m >= 0 ? ObjTableMapName(m) : "(未识别)", nCand);
        // 根分布：真节点共享同一个根；分散说明内存里有同名假节点。
        int shownRoots = 0;
        for (int i = 0; i < nCand && shownRoots < 8 && w + 96 < sizeof(db); ++i) {
            bool seen = false;
            for (int j = 0; j < i; ++j) if (cands[j].root == cands[i].root) { seen = true; break; }
            if (seen) continue;
            int c = 0;
            for (int j = 0; j < nCand; ++j) if (cands[j].root == cands[i].root) ++c;
            w += _snprintf_s(db + w, sizeof(db) - w, _TRUNCATE,
                             "  root=%08X x%d\n", (unsigned)cands[i].root, c);
            ++shownRoots;
        }
        int ci = 0;
        for (int i = 0; i < nd && w + 200 < sizeof(db); ++i) {
            int take = (cnts[i] < 6) ? cnts[i] : 6;
            if (ci + take > nCand) take = nCand - ci;
            w += _snprintf_s(db + w, sizeof(db) - w, _TRUNCATE,
                             "H=%08X %c[%s] c=%d", hs[i], kinds[i], names[i], cnts[i]);
            // 现行去重逻辑会挑哪个：优先 P 合法（在树里），否则取第一个
            int pick = -1;
            for (int k = 0; k < take; ++k) {
                if (pick < 0) pick = ci + k;
                if (cands[ci + k].P >= 0x01000000u) { pick = ci + k; break; }
            }
            if (pick >= 0)
                w += _snprintf_s(db + w, sizeof(db) - w, _TRUNCATE,
                                 " pick=%08X val=%08X scope=%08X root=%08X d=%d",
                                 (unsigned)cands[pick].node, cands[pick].value,
                                 cands[pick].scope, (unsigned)cands[pick].root,
                                 cands[pick].depth);
            w += _snprintf_s(db + w, sizeof(db) - w, _TRUNCATE, "\n");
            if (showAll || cnts[i] != 1) {
                for (int k = 0; k < take && w + 160 < sizeof(db); ++k) {
                    const ScriptNodeCand& c = cands[ci + k];
                    w += _snprintf_s(db + w, sizeof(db) - w, _TRUNCATE,
                                     "    #%08X L=%08X P=%08X R=%08X scope=%08X val=%08X root=%08X d=%d\n",
                                     (unsigned)c.node, c.L, c.P, c.R, c.scope, c.value,
                                     (unsigned)c.root, c.depth);
                }
            }
            ci += take;
        }
        HttpSend(c, db, (int)w);
        return;
    } else if (strcmp(path, "/objdbg") == 0) {
        // 诊断：目标表解析后的内部索引（排查 map/obj 错位）
        static char ob[8192];
        size_t w = 0;
        const int nm = ObjTableMapCount();
        w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE, "maps=%d\n", nm);
        for (int m = 0; m < nm && w + 160 < sizeof(ob); ++m) {
            w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE, "  M[%d] %s objs=%d\n",
                             m, ObjTableMapName(m), ObjTableMapObjCount(m));
            for (int i = 0; i < ObjTableMapObjCount(m) && i < 12 && w + 200 < sizeof(ob); ++i) {
                const ObjItemInfo* it = ObjTableMapObj(m, i);
                w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                                 "      O[%d] %s first=%d n=%d\n",
                                 i, it->name, it->firstPath, it->pathCount);
                const ObjPathInfo* pi = ObjTablePath(it->firstPath);
                if (pi) w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                                         "          dep0=%s deps=%d\n",
                                         pi->nDeps ? pi->deps[0].name : "-", pi->nDeps);
            }
        }
        HttpSend(c, ob, (int)w);
        return;
    } else if (strcmp(path, "/objectives") == 0) {
        // 战役目标清单：扫一次脚本节点表 → 自动识别当前关卡 → 列出目标/完成路径/依赖状态。
        // 依赖标记：F=flag(置1) N=取反flag(置0) T=timer(写过期)；ok=已满足 no=未满足 absent=节点不存在
        static char ob[24576];
        // 先用当前关卡的 .map 现场生成目标表（覆盖内置表没收录的图）。失败就沿用原表。
        ObjTableUseScript();
        const int nNode = ScriptNodeScan();
        int score = 0;
        const int mAuto = ObjDetectMap(&score);
        // ?map=N 直接指定关卡（N 见 /objdbg 的 M[i]）；自动识别会因跨关卡同名的 timer 误判
        const int mreq = GetParamInt(query, "map", -1);
        const int m = (mreq >= 0 && mreq < ObjTableMapCount()) ? mreq : mAuto;
        size_t w = 0;
        w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                         "nodes=%d | map=%s | score=%d%s\n"
                         "table=%s | %s\n",
                         nNode, m >= 0 ? ObjTableMapName(m) : "(未识别)", score,
                         (mreq >= 0 && mreq != mAuto) ? " [手动指定]" : "",
                         ObjTableSourceKind() ? "script" : "builtin",
                         ObjTableSourceNote());
        if (m >= 0) {
            const int nobj = ObjTableMapObjCount(m);
            for (int i = 0; i < nobj && w + 1200 < sizeof(ob); ++i) {
                const ObjItemInfo* it = ObjTableMapObj(m, i);
                w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE, "[%d] %s\n", i, it->name);
                for (int k = 0; k < it->pathCount && w + 640 < sizeof(ob); ++k) {
                    const int p = it->firstPath + k;
                    const ObjPathInfo* pi = ObjTablePath(p);
                    if (!pi) continue;
                    w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                                     "    p=%d other=%d :", k, pi->otherConds);
                    for (int d = 0; d < pi->nDeps && w + 160 < sizeof(ob); ++d) {
                        const int st = ObjDepState(pi->deps[d].name, pi->deps[d].kind);
                        w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE, " %c[%s]=%s",
                                         pi->deps[d].kind, pi->deps[d].name,
                                         st == 1 ? "ok" : (st == 0 ? "no" : "absent"));
                    }
                    w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE, "\n");
                }
            }
            w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                             "\nPOST /objdone?i=<目标序号>[&p=<路径序号>] 完成该目标\n");
        }
        HttpSend(c, ob, (int)w);
        return;
    } else if (strcmp(path, "/objdone") == 0) {
        // 完成某个战役目标：把一条完成路径上的依赖全部拨到位 —— 走脚本原本的判定路径，
        // 下一帧脚本自己执行 DO 块（打勾 / 挂计时器 / 解除无敌 / 推进后续），后续链完整。
        static char ob[8192];
        const int nNode = ScriptNodeScan();
        int score = 0;
        const int m = ObjDetectMap(&score);
        const int oi = GetParamInt(query, "i", -1);
        const int psel = GetParamInt(query, "p", -1);
        size_t w = 0;
        if (m < 0) {
            w += _snprintf_s(ob, sizeof(ob), _TRUNCATE,
                             "未识别当前关卡（nodes=%d）—— 先进对局再试\n", nNode);
            HttpSend(c, ob, (int)w);
            return;
        }
        const ObjItemInfo* it = ObjTableMapObj(m, oi);
        if (!it) {
            w += _snprintf_s(ob, sizeof(ob), _TRUNCATE,
                             "目标序号越界：i=%d，本关共 %d 个目标\n", oi,
                             ObjTableMapObjCount(m));
            HttpSend(c, ob, (int)w);
            return;
        }
        // 选路径：指定了就照办，否则选 other 条件最少的一条
        int pick = -1;
        if (psel >= 0 && psel < it->pathCount) pick = it->firstPath + psel;
        else {
            int bestOther = 1 << 30;
            for (int k = 0; k < it->pathCount; ++k) {
                const ObjPathInfo* pi = ObjTablePath(it->firstPath + k);
                if (!pi) continue;
                if (pi->otherConds < bestOther) { bestOther = pi->otherConds; pick = it->firstPath + k; }
            }
        }
        if (pick < 0) {
            w += _snprintf_s(ob, sizeof(ob), _TRUNCATE, "该目标没有可用的完成路径\n");
            HttpSend(c, ob, (int)w);
            return;
        }
        const ObjPathInfo* pi = ObjTablePath(pick);
        w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                         "%s | map=%s | path=%d other=%d deps=%d\n",
                         it->name, ObjTableMapName(m), pick - it->firstPath,
                         pi->otherConds, pi->nDeps);
        int nOk = 0, nMiss = 0;
        for (int d = 0; d < pi->nDeps; ++d) {
            const uint32_t hash = ObjNameHash(pi->deps[d].name);
            const char kind = pi->deps[d].kind;
            uintptr_t node = 0;
            if (!ScriptNodeAddr(hash, &node)) {
                w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                                 "  %c[%s] 节点不存在，跳过\n", kind, pi->deps[d].name);
                ++nMiss;
                continue;
            }
            const int mode = (kind == 'N') ? 2 : ((kind == 'T') ? 0 : 1);
            const int val = 0;   // flag 置 0 / timer 写 0 = 已过期
            int a3[3];
            a3[0] = (int)(intptr_t)node;
            a3[1] = val;
            a3[2] = mode;
            char rr[128] = { 0 };
            PostAndWaitN(41, a3, 3, rr, sizeof(rr));
            w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                             "  %c[%s] -> %s\n", kind, pi->deps[d].name,
                             rr[0] ? rr : "?");
            ++nOk;
        }
        w += _snprintf_s(ob + w, sizeof(ob) - w, _TRUNCATE,
                         "写入 %d 项（%d 项节点缺失）。若 other>0，还需满足其余实体条件才会打勾。\n",
                         nOk, nMiss);
        HttpSend(c, ob, (int)w);
        return;
    } else if (strcmp(path, "/btnprobe") == 0) {
        // 0x1C 探针结果：建造页按钮对象指针清单（去重）。配合 /read 读 +0x18(Template) /
        // +0x1C / +0x3D(enabled 位)，用来判定「灰」到底由哪一层写下去。
        static char pb[2048];
        size_t w = 0;
        const uint32_t n = g_bpCount > 64 ? 64 : g_bpCount;
        w += _snprintf_s(pb, sizeof(pb), _TRUNCATE, "btnprobe on=%d n=%u\n",
                         GetFeature(0x1C) ? 1 : 0, n);
        for (uint32_t i = 0; i < n && w + 40 < sizeof(pb); i++)
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE, "  [%2u] %08X\n", i, g_bpBuf[i]);
        HttpSend(c, pb, (int)strlen(pb));
        return;
    } else if (strcmp(path, "/extkey") == 0) {
        // 0x1F「扩展模式列表」：查表前换 cs key。只读计数器 + 最近一次映射，便于判断
        //   收窄模式到底是「没触发」「配对表没命中」还是「归属判不出」。
        static char pb[1024];
        uint32_t d[14] = { 0 };
        const uint32_t n = CsKeyDump(d, 14);
        size_t w = _snprintf_s(pb, sizeof(pb), _TRUNCATE,
                               "extkey on=%d ai=%d | 进入=%u 已换=%u 判不出归属=%u 配对=%u\n",
                               GetFeature(FID_EXTKEY) ? 1 : 0, GetFeature(FID_EXTKEYAI) ? 1 : 0,
                               n > 0 ? d[0] : 0, n > 1 ? d[1] : 0,
                               n > 2 ? d[2] : 0, n > 3 ? d[3] : 0);
        if (n >= 8)
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  最近 key=%08X -> %08X | producer=%08X owner=%08X\n",
                             d[4], d[5], d[6], d[7]);
        if (n >= 9)
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  收窄用本机=%08X（现走玩家链） 缓存=%08X\n", d[8], g_localPlayerObj);
        if (n >= 11)
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  可点白名单=%u 条 / 求差集配对=%u 组 / 构建器最近 cs=%08X\n", d[9], d[10], g_builderLastCs);
        if (n >= 13)
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  缓存写回=%u 次 / 失败=%u 次（Thing+0x464 = 扩展版 key）\n", d[11], d[12]);
        for (uint32_t i = 0; i < g_builderRingN && w < sizeof(pb) - 48; i++) {
            const uint32_t slot = i % 8;
            if (!g_builderRing[slot][0]) continue;
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  cs=%08X 条目=%u\n", g_builderRing[slot][0], g_builderRing[slot][1]);
        }
        HttpSend(c, pb, (int)strlen(pb));
        return;
    } else if (strcmp(path, "/csdump") == 0) {
        // 按 CommandSet 名字哈希导出条目模板哈希（只读）：核对「换 key 之后到底拿到哪份列表」。
        static char pb[2048];
        char kb[16];
        const uint32_t key = GetParam(query, "key", kb, sizeof(kb)) ? (uint32_t)strtoul(kb, nullptr, 0) : 0u;
        uint32_t d[64] = { 0 };
        const uint32_t n = CsDumpByKey(key, d, 64);
        size_t w = _snprintf_s(pb, sizeof(pb), _TRUNCATE,
                               "csdump key=%08X cs=%08X 条目=%u\n", key, n > 0 ? d[0] : 0, n > 1 ? d[1] : 0);
        for (uint32_t i = 2; i < n && w < sizeof(pb) - 16; i++)
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE, "  %08X\n", d[i]);
        HttpSend(c, pb, (int)strlen(pb));
        return;
    } else if (strcmp(path, "/canprobe") == 0) {
        // 建造按钮「第二道门」全量取证（只读）：门返回非 0 → 走 setDisabled（灰）。
        //   每次建造页刷新，每个按钮都会记录一条 {模板哈希, 门返回, arg0, 次数}。
        static char pb[2048];
        {
            char rb[8];
            if (GetParam(query, "reset", rb, sizeof(rb)) && rb[0] && rb[0] != '0') { g_cbRingN = 0; g_cbCount = 0; }
            if (GetParam(query, "on", rb, sizeof(rb)) && rb[0]) g_cbProbeOn = (rb[0] != '0') ? 1u : 0u;
            char hb[16];
            if (GetParam(query, "hash", hb, sizeof(hb)) && hb[0]) g_cbTargetHash = (uint32_t)strtoul(hb, nullptr, 0);
        }
        uint32_t d[24 * 4] = { 0 };
        const uint32_t n = CanProbeDump(d, 24 * 4);
        size_t w = _snprintf_s(pb, sizeof(pb), _TRUNCATE,
                               "canprobe on=%u 命中=%u 条目=%u | 盯=%08X（?on=0 关闭 / ?reset=1 清空）\n",
                               g_cbProbeOn, g_cbCount, n / 4, g_cbTargetHash);
        for (uint32_t i = 0; i + 4 <= n && w < sizeof(pb) - 96; i += 4) {
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  tpl=%08X ret=%u arg0=%08X n=%u\n", d[i], d[i + 1], d[i + 2], d[i + 3]);
        }
        HttpSend(c, pb, (int)strlen(pb));
        return;
    } else if (strcmp(path, "/buildext") == 0) {
        // 战役建造页补全扩展建筑（g_flags[0x1D]）状态 + 建造者类 CommandSet 摘要。
        // 首次调用会触发一次全内存扫描（数百 ms），结果按局缓存。
        static char pb[4096];
        static uint32_t dump[512];
        size_t w = 0;
        // ?apply=1 才真写内存；默认演练（只记账），防止候选选错直接写坏游戏对象
        {
            char ab[8];
            if (GetParam(query, "apply", ab, sizeof(ab))) g_extApply = (ab[0] == '1');
        }
        // ?fixone=0x0DCCDCD0：只修这一个 cs（逐步验证用，崩了也只影响这一处）
        {
            char cb[16];
            if (GetParam(query, "fixone", cb, sizeof(cb))) {
                const uint32_t one = (uint32_t)strtoul(cb, nullptr, 0);
                g_extApply = true;
                const uint32_t r = Ra3BuildExtFix(one);
                w += _snprintf_s(pb, sizeof(pb), _TRUNCATE,
                                 "fixone cs=%08X -> %s (%08X) | 生效=%u 演练=%u\n",
                                 one, r ? "已替换" : "未替换", r, g_extFixCount, g_extDryCount);
                HttpSend(c, pb, (int)strlen(pb));
                return;
            }
        }
        // ?fixall=1：立刻对内存里所有建造者 cs 跑一次修正（诊断用，不依赖建造页构建时机）
        if (GetParamInt(query, "fixall", 0)) {
            uint32_t ch = BuildExtFixAll();
            w += _snprintf_s(pb, sizeof(pb), _TRUNCATE, "fixall changed=%u | 生效=%u 演练=%u 最近 cs=%08X -> inner=%08X\n",
                             ch, g_extFixCount, g_extDryCount, g_extLastCs, g_extLastDst);
            HttpSend(c, pb, (int)strlen(pb));
            return;
        }
        // ?repl=0xCS：手动对单个 cs 跑一次「换句柄」匹配（不写内存），用于定位匹配失败
        {
            char db[16];
            if (GetParam(query, "repl", db, sizeof(db))) {
                const uint32_t one = (uint32_t)strtoul(db, nullptr, 0);
                const uint32_t r = ReplaceBuildExtCs(one);
                w += _snprintf_s(pb, sizeof(pb), _TRUNCATE,
                                 "repl cs=%08X -> %08X %s | 调用=%u 生效=%u 最近 %08X -> %08X\n",
                                 one, r, (r != one) ? "已换" : "未换（同族完整版没匹配上，或它本身已是完整版）",
                                 g_extCallCount, g_extFixCount, g_extLastCs, g_extLastDst);
                HttpSend(c, pb, (int)strlen(pb));
                return;
            }
        }
        // ?btnreal=1 才真调 setEnabled；默认只计数（0x1E 的两级开关，防再崩）
        {
            char rb[8];
            if (GetParam(query, "btnreal", rb, sizeof(rb))) g_btnForceReal = (rb[0] == '1');
        }
        uint32_t n = BuildExtDump(dump, 512);
        w += _snprintf_s(pb, sizeof(pb), _TRUNCATE,
                         "buildext on=%d apply=%d | cs=%u 建造者=%u 含扩展=%u 扫描=%ums | 生效=%u 演练=%u 最近 cs=%08X -> inner=%08X\n",
                         GetFeature(FID_BUILDEXT) ? 1 : 0, g_extApply ? 1 : 0,
                         n >= 4 ? dump[0] : 0, n >= 4 ? dump[1] : 0,
                         n >= 4 ? dump[2] : 0, n >= 4 ? dump[3] : 0,
                         g_extFixCount, g_extDryCount, g_extLastCs, g_extLastDst);
        {
            // 只读取证：最近命中的按钮对象 —— 读它的 Template(+0x18) 与启用位(+0x3D)。
            // +0x3D=1 亮/可点，0 灰。用于判定 0x1E 到底有没有把扩展建筑放行。
            uint32_t tpl = 0;
            int en = -1;
            if (g_btnLastObj) {
                uint32_t v = 0;
                if (RdBytes(g_btnLastObj + 0x18, &v, 4)) tpl = v;
                uint8_t b = 0xFF;
                if (RdBytes(g_btnLastObj + 0x3D, &b, 1)) en = (int)b;
            }
            char tplName[48] = "-";
            (void)tplName;
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "btn1E on=%d real=%d 命中=%u | 最近按钮=%08X tpl=%08X hash=%08X 启用位=%d | 灰来自=%08X arg0=%08X\n",
                             GetFeature(FID_BTNENABLE) ? 1 : 0, g_btnForceReal ? 1 : 0,
                             g_btnForceCount, g_btnLastObj, tpl, g_btnLastHash,
                             en,
                             g_setDisRet ? g_setDisRet - static_cast<uint32_t>(MainModuleBase()) : 0,
                             g_setDisArg0);
        }
        for (uint32_t i = 4; i + 6 <= n && w + 128 < sizeof(pb); i += 6) {
            w += _snprintf_s(pb + w, sizeof(pb) - w, _TRUNCATE,
                             "  cs=%08X inner=%08X vt=%08X count=%u grp=%d%s\n",
                             dump[i], dump[i + 1], dump[i + 4], dump[i + 2] & 0xFFFFu,
                             (int)dump[i + 3],
                             (dump[i + 2] & 0x80000000u) ? "  含扩展" : "");
        }
        HttpSend(c, pb, (int)strlen(pb));
        return;
    } else if (strcmp(path, "/scratch") == 0) {
        // Coord3D 传参缓冲：写 DLL 自有内存，回地址。仅 RE 实验用。
        char vb[32] = { 0 };
        float x = 0, y = 0, z = 0;
        if (GetParam(query, "x", vb, sizeof(vb))) x = strtof(vb, nullptr);
        if (GetParam(query, "y", vb, sizeof(vb))) y = strtof(vb, nullptr);
        if (GetParam(query, "z", vb, sizeof(vb))) z = strtof(vb, nullptr);
        int idx = GetParamInt(query, "idx", 0) ? 4 : 0;
        g_coordScratch[idx + 0] = x; g_coordScratch[idx + 1] = y; g_coordScratch[idx + 2] = z;
        _snprintf_s(out, sizeof(out), _TRUNCATE,
                    "scratch @%08X = (%.2f, %.2f, %.2f)",
                    (unsigned)(uintptr_t)&g_coordScratch[idx], x, y, z);
        HttpSend(c, out, (int)strlen(out));
        return;
    } else {
        HttpSend(c, "404 (see /help)", 14);
        return;
    }
    char r[1024] = { 0 };
#ifdef RA3_NO_OVERLAY
    // 无 overlay 构建：没有 Present detour 泵命令队列，/toggle 必须在本线程直接改标志
    if (fn == 14) {
        SetFeature(args[0], args[1] != 0);
        char rb[64];
        _snprintf_s(rb, sizeof(rb), _TRUNCATE, "ok toggle %d=%d\n", args[0], args[1]);
        HttpSend(c, rb, (int)strlen(rb));
        return;
    }
#endif
    if (fn == 20) {
        // aicall：由 HTTP 线程直接 PostMessage 给主线程。经渲染线程再 SendMessage 会和
        //   等收帧的主线程互等（2026-11-07 实测 /aicall、/kill 全部 2 秒超时）。
        ThisCallReq req = { (uintptr_t)(uint32_t)args[0], (uintptr_t)(uint32_t)args[1],
                            (uintptr_t)(uint32_t)args[2], (uintptr_t)(uint32_t)args[3],
                            (uintptr_t)(uint32_t)args[4], args[5], 0 };
        intptr_t ignored = 0;
        if (PostToGameThread(ThisCallOnMainThunk, &req, &ignored, 2000))
            _snprintf_s(r, sizeof(r), _TRUNCATE, "aicall fn=%08X this=%08X ret=%08X",
                        (unsigned)args[0], (unsigned)args[1], (unsigned)req.ret);
        else
            _snprintf_s(r, sizeof(r), _TRUNCATE,
                        "aicall fn=%08X this=%08X 未执行：游戏主线程 2 秒未响应",
                        (unsigned)args[0], (unsigned)args[1]);
    } else {
        PostAndWaitN(fn, args, na, r, sizeof(r));
    }
    _snprintf_s(out, sizeof(out), _TRUNCATE, "%s", r);
    if (isAi) { InterlockedIncrement(&g_aiCalls); AiLogLine("AI %s -> %s", path, r); }
    HttpSend(c, out, (int)strlen(out));
}

DWORD WINAPI HttpThread(LPVOID) {
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return 0;
    g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_listen == INVALID_SOCKET) { WSACleanup(); return 0; }

    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(17832);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    BOOL yes = TRUE;
    setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
    if (bind(g_listen, (sockaddr*)&a, sizeof(a)) != 0) {
        OverlayLogLine(OVLOG_ERR, "[接口] 端口 17832 绑定失败（可能已被占用）");
        closesocket(g_listen); g_listen = INVALID_SOCKET; WSACleanup(); return 0;
    }
    listen(g_listen, 4);
    OverlayLogLine(OVLOG_OK, "[接口] 已监听 http://127.0.0.1:17832  （/help 看用法）");

    while (!g_stop) {
        BattlefieldPump();                       // 面板请求的战场刷新（在本线程扫，不卡渲染）
        fd_set f; FD_ZERO(&f); FD_SET(g_listen, &f);
        timeval tv = { 0, 200000 };
        const int sel = select(0, &f, nullptr, nullptr, &tv);
        if (sel <= 0) continue;
        SOCKET c = accept(g_listen, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        DWORD tmo = 2000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
        char req[2048] = { 0 };
        recv(c, req, sizeof(req) - 1, 0);
        __try { Handle(c, req); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        closesocket(c);
    }
    if (g_listen != INVALID_SOCKET) closesocket(g_listen);
    WSACleanup();
    return 0;
}

} // namespace

void HttpApiStart(int port) {
    (void)port;
    AiCsInit();
    InterlockedExchange(&g_stop, 0);
    g_httpThread = CreateThread(nullptr, 0, HttpThread, nullptr, 0, nullptr);
}

void HttpApiStop() { InterlockedExchange(&g_stop, 1); }

bool HttpApiJoin() {
    if (!g_httpThread) return true;   // 未启动
    // 最坏情况：线程正卡在一次变更命令的回执等待（kCmdWaitMs=2500）→ 4s 上限足够
    if (WaitForSingleObject(g_httpThread, 4000) != WAIT_OBJECT_0) return false;
    CloseHandle(g_httpThread);
    g_httpThread = nullptr;
    return true;
}

void HttpApiPump() {
    if (g_cmd.state != 1) return;
    CmdSlot& c = g_cmd;
    c.out[0] = 0;
    __try { ExecCmd(c); } __except (EXCEPTION_EXECUTE_HANDLER) {
        _snprintf_s(c.out, sizeof(c.out), _TRUNCATE, "exception in cmd");
    }
    InterlockedExchange(&g_cmd.state, 2);
}

// ---- 脑机接口（MCP）对外 ----
void AiLogLine(const char* fmt, ...) {
    char tmp[160];
    va_list ap; va_start(ap, fmt);
    _vsnprintf_s(tmp, sizeof(tmp), _TRUNCATE, fmt, ap);
    va_end(ap);

    AiCsEnter();
    SYSTEMTIME st; GetLocalTime(&st);
    int idx = static_cast<int>(g_aiLogHead) % kAiLogMax;
    if (idx < 0) idx = 0;
    _snprintf_s(g_aiLog[idx].t, sizeof(g_aiLog[idx].t), _TRUNCATE, "%02d:%02d:%02d",
                st.wHour, st.wMinute, st.wSecond);
    _snprintf_s(g_aiLog[idx].text, sizeof(g_aiLog[idx].text), _TRUNCATE, "%s", tmp);
    InterlockedExchange(&g_aiLogHead, (idx + 1) % kAiLogMax);
    if (g_aiLogCount < kAiLogMax) InterlockedIncrement(&g_aiLogCount);
    AiCsLeave();

    OverlayLogLine(OVLOG_INFO, tmp);
}

bool AiOpen() { return g_aiOpen != 0; }

void SetAiOpen(bool on) {
    // 兼容保留（2026-10-16 取消总闸）：此开关已不再拦截任何请求，仅翻标志 + 记一行日志。
    InterlockedExchange(&g_aiOpen, on ? 1 : 0);
    AiLogLine("[脑机] 开关 %s（提示：接口恒开放，此开关不再拦截请求）", on ? "开" : "关");
}

int AiCallCount() { return static_cast<int>(g_aiCalls); }
int AiRejectCount() { return static_cast<int>(g_aiRejects); }

const char* HttpListenLine() {
    return (g_listen != INVALID_SOCKET) ? "127.0.0.1:17832" : "未监听";
}

int AiLogDump(char* buf, int n, int maxLines) {
    if (!buf || n <= 0) return 0;
    AiCsEnter();
    const int count = static_cast<int>(g_aiLogCount);
    const int head = static_cast<int>(g_aiLogHead);
    const int total = count;
    int begin = total - (maxLines > 0 ? maxLines : total);
    if (begin < 0) begin = 0;
    const int startIdx = (count >= kAiLogMax) ? head : 0;
    int w = 0;
    for (int i = begin; i < total; ++i) {
        const AiLine& L = g_aiLog[(startIdx + i) % kAiLogMax];
        int k = _snprintf_s(buf + w, n - w, _TRUNCATE, "%s  %s\n", L.t, L.text);
        if (k <= 0) break;
        w += k;
        if (w >= n - 2) break;
    }
    AiCsLeave();
    return w;
}

} // namespace ra3
