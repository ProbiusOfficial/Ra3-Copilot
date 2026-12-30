// updater.h - 启动器自更新（增量补丁 / 完整包）
#pragma once
#include <string>

namespace upd {

struct Plan {
    std::wstring version;        // 远端版本（不带 v）
    std::wstring exeName;
    unsigned long long exeSize = 0;
    std::wstring exeSha;
    bool usePatch = false;
    std::wstring patchName;
    unsigned long long patchSize = 0;
    std::wstring patchSha;
    std::wstring fromVersion;
    std::wstring message;        // 失败原因 / 说明
};

enum class Status { UpToDate, Available, Error };

// 当前 exe 的完整路径
std::wstring SelfPath();

// 查询最新版本；有新版本时按当前 exe 的 sha 选增量补丁或完整包
Status Check(const std::wstring& selfPath, const std::wstring& currentVersion, Plan& plan);

// 下载（增量补丁或完整包）→ 校验 → 写到 <selfPath>.new 并在运行目录记录 pending
bool Stage(const std::wstring& selfPath, const std::wstring& runtimeDir, const Plan& plan,
           bool& usedPatch, std::wstring& message);

// 有 pending 且暂存件校验通过时切换 exe；返回是否已切换
bool SwapIfPending(const std::wstring& selfPath, const std::wstring& runtimeDir,
                   std::wstring& versionOut, std::wstring& errOut);

// 清理上次切换残留的 .old / 半成品 .part / 孤立 .new
void CleanupStale(const std::wstring& selfPath, const std::wstring& runtimeDir);

} // namespace upd
