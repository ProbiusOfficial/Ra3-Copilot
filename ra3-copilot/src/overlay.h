// overlay.h - 进程内覆盖层（真·游戏内绘制：MinHook inline hook d3d9 渲染函数）
#pragma once
#include <cstdint>
#include <windows.h>

namespace ra3 {

struct OverlayConfig {
    bool  visible   = false;   // UI 显隐（INSERT 切换）
    float scale     = 1.0f;    // 用户附加缩放：实际 = 系统 DPI × 此值（4K/高 DPI 屏靠它放大）
    float alpha     = 0.95f;   // 窗口不透明度
    int   addAmount = 10000;   // 「加钱」每次金额
    bool  blockInput = true;   // 鼠标在菜单上时，吞掉点击（不让游戏也收到）
    int   posMode    = 0;      // 落点来源：0=视野中心 1=选中单位 2=游戏光标
    bool  diskLog    = false;  // 详细日志落盘（崩溃定位）：写 <DLL 目录>\ra3copilot_log.txt
    bool  showSelDiag = false; // 输出面板里显示「选中单位调试详情」
};

extern OverlayConfig g_cfg;

// 工作线程入口：装功能 hook -> 建自己的窗口与设备 -> 渲染循环
void OverlayInit();

struct OverlayStatus {
    HWND  wnd        = nullptr;
    void* device     = nullptr;   // IDirect3DDevice9*
    bool  wndCreated = false;
    bool  devCreated = false;
    bool  imguiReady = false;
};
extern OverlayStatus g_ov;
extern HMODULE g_hSelf;   // DLL 自身句柄（dllmain 保存；热重载自卸载用）

// 热重载：受理卸载请求（/unload 调用）—— 渲染线程在下一个 Present 内拆卸并自卸载
void RequestUnload();

// 呼出键名（"Ctrl+Insert" 形式）。热重载后面板回到隐藏态，排查「按什么键能叫出来」用。
void OverlayToggleKeyName(char* out, int n);

// 渲染/输入遥测（/render）：Present 命中数、ImGui 是否就绪、呼出键边沿、前台判定都在这。
// 面板画不出来时唯一可查的东西——它不依赖渲染线程，渲染停摆也答得出来。
void OverlayRenderTelemetry(char* out, int n);

// ---- 日志桥（供 actions.cpp 写进界面「输出记录」）----
enum { OVLOG_INFO = 0, OVLOG_OK, OVLOG_WARN, OVLOG_ERR };
void OverlayLogLine(int kind, const char* text);

// 游戏主窗口句柄（渲染初始化时捕获；未就绪时现场枚举一次）。
// 「视野中心」落点要拿它的客户区尺寸算中心像素。
HWND GameWindow();

// 游戏主线程（创建游戏窗口、跑逻辑与 Lua 脚本的线程）。0 = 还没捕获到。
// 渲染跑在另一条线程上：实测 BeginScene tid=1092，而脚本/死亡处理崩在 tid=260。
// 从渲染线程直接走死亡流程会与脚本线程打架 → 闪退；危险游戏动作必须投递回主线程。
DWORD GameMainTid();
// 把 fn(arg) 投递到游戏主线程执行（SendMessageTimeout，超时返回 false）。
// 当前已在主线程时直接调用。返回 true 表示 fn 执行过，*out = 其返回值。
bool CallOnGameThread(int (*fn)(void*), void* arg, intptr_t* out, DWORD timeoutMs);
// 非阻塞投递版：PostMessage + 事件等待。渲染线程用 SendMessage 会和「等收帧」的主线程互等
//   （2026-11-07 实测 /aicall、/kill 全部 2 秒超时）。调用方阻塞，渲染线程不受影响。
bool PostToGameThread(int (*fn)(void*), void* arg, intptr_t* out, DWORD timeoutMs);

// 取最近捕获的 d3d9 视图矩阵（相机）—— 仅诊断用：游戏不走 SetTransform 传 3D 相机
// （实测 34530 次调用全是单位矩阵），所以落点不能用它做反投影；返回是否有效
bool GetViewMatrix(float out[16]);
// 取 view+projection+viewport（供"光标处生成"反投影用）
bool GetCamData(float view[16], float proj[16], int vp[4]);
int  ViewRejects();   // 被"3D相机过滤"拒掉的视图矩阵次数
// vtable 诊断：out[0..4]=vt16/17/42/44/45 函数地址，[5]=device，[6]=d3d9.dll 基址，[7]=VIEW 是否来自 hook
void GetVtInfo(uint32_t out[8]);
// 原始 VIEW 矩阵诊断（不过滤）：lastMat/minMat 各 16 float；末次/最小的 _33；调用次数
void GetRawView(float lastMat[16], float* lastFz, float minMat[16], float* minFz, int* count);

// ---- 启动探针（文件式）----
// 注入 DLL 读不到注入器进程的环境变量，诊断开关只能走文件：
//   <DLL 目录>\ra3copilot_debug.ini；每次注入截断并重写 ra3copilot_boot.txt。
void BootLog(const char* fmt, ...);
int  DebugHookMax();       // -1=全部功能 hook；N=只装前 N 个站点
int  DebugRenderSteps();   // 0=跳过渲染 hook；1..5=逐段执行

// 调试接口用：
int  OverlayLogDump(char* buf, int n, int maxLines);  // 导出输出记录尾部
void OverlaySetCrate(int idx, int count);              // 设置空投箱类型/数量
const char* DiskLogPath();                             // 日志落盘文件完整路径（设置页显示用）
const char* DllDir();                                  // 本 DLL 所在目录（带结尾反斜杠）

// ---- 单位召唤 / 空投箱（后端；当前为占位实现，见 overlay.cpp 末尾）----
// hash = 支援单位对象类型哈希（见 units_corona.h）；ownerPlayer 0=己方,1..8=玩家N
bool SpawnSupportUnit(uint32_t hash, int count, int ownerPlayer, bool atMouse, const char* name);
bool DropCrate(int ownerPlayer, int count, bool atMouse);

} // namespace ra3
