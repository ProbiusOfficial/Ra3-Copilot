#!/usr/bin/env bash
# Ra3-Copilot Linux / Steam Proton 启动与监听脚本（零游戏目录残留）
#
# 用法：
#   ./ra3copilot.sh            # 默认进入 watch 模式：检测到游戏自动注入，关闭脚本自动卸载
#   ./ra3copilot.sh watch      # 同上
#   ./ra3copilot.sh inject     # 单次注入
#   ./ra3copilot.sh unload     # 单次卸载
#   ./ra3copilot.sh status     # 查看游戏进程与注入状态
#   ./ra3copilot.sh ping       # 查 127.0.0.1:17832 接口
#   ./ra3copilot.sh launch %command%   # Steam 启动项：拉起游戏并在进程出现后自动注入
#
# 可放在任意独立目录（例如 ~/.local/share/ra3-copilot/），不需要也不建议放进游戏目录。
set -euo pipefail

if SELF="$(readlink -f "$0" 2>/dev/null)" && [ -n "$SELF" ]; then
  :
else
  SELF="$(cd "$(dirname "$0")" && pwd)/$(basename "$0")"
fi
SELF_DIR="$(dirname "$SELF")"
XDG_DATA="${XDG_DATA_HOME:-$HOME/.local/share}/ra3-copilot"
XDG_STATE="${XDG_STATE_HOME:-$HOME/.local/state}/ra3-copilot"

resolve_runtime_dir() {
  local cand
  for cand in \
    "${RA3_COPILOT_DIR:-}" \
    "$SELF_DIR/Ra3Copilot-win" \
    "$SELF_DIR" \
    "$XDG_DATA/Ra3Copilot-win" \
    "$XDG_DATA" \
    "${RA3_DIR:+$RA3_DIR/Ra3Copilot-win}"; do
    [ -n "$cand" ] || continue
    if [ -f "$cand/injector.exe" ] && [ -f "$cand/ra3copilot.dll" ]; then
      echo "$cand"
      return 0
    fi
  done
  return 1
}

DIR="$(resolve_runtime_dir || true)"
if [ -z "$DIR" ]; then
  echo "找不到 injector.exe / ra3copilot.dll。"
  echo "请将 Linux 发布包解压到独立目录（如 $XDG_DATA），或通过 RA3_COPILOT_DIR 指定目录。"
  exit 1
fi

mkdir -p "$XDG_STATE"

find_game_pid() {
  local d comm
  for d in /proc/[0-9]*; do
    [ -r "$d/comm" ] || continue
    comm="$(cat "$d/comm" 2>/dev/null || true)"
    case "${comm,,}" in
      ra3_1.12.game) ;;
      *) continue ;;
    esac
    grep -q '^State:[[:space:]]*Z' "$d/status" 2>/dev/null && continue
    echo "${d#/proc/}"
    return 0
  done
  return 1
}

http_ping() {
  curl -fsS -m 1 http://127.0.0.1:17832/ping >/dev/null 2>&1
}

resolve_proton_env() {
  local pid="$1"
  WINEPREFIX="$(tr '\0' '\n' < "/proc/$pid/environ" 2>/dev/null | sed -n 's/^WINEPREFIX=//p' | head -1)"
  TOOLS="$(tr '\0' '\n' < "/proc/$pid/environ" 2>/dev/null | sed -n 's/^STEAM_COMPAT_TOOL_PATHS=//p' | head -1)"
  OVR="$(tr '\0' '\n' < "/proc/$pid/environ" 2>/dev/null | sed -n 's/^WINEDLLOVERRIDES=//p' | head -1)"
  WINE=""
  local oldifs="$IFS" p
  IFS=':'
  for p in $TOOLS; do
    if [ -x "$p/files/bin/wine" ]; then WINE="$p"; break; fi
  done
  IFS="$oldifs"
  WINE="${WINE:-$HOME/.local/share/Steam/compatibilitytools.d/Proton-GE Latest}"
  [ -x "$WINE/files/bin/wine" ] || { echo "找不到 Proton wine: $WINE" >&2; return 1; }
  return 0
}

run_injector() {
  local pid="$1"; shift
  resolve_proton_env "$pid" || return 1
  (
    cd "$DIR"
    env WINEPREFIX="$WINEPREFIX" WINEDLLOVERRIDES="${OVR:-}" DISPLAY="${DISPLAY:-:1}" \
      "$WINE/files/bin/wine" ./injector.exe "$@" 2>&1 | iconv -f GBK -t UTF-8 2>/dev/null || true
  )
}

do_inject() {
  local pid="$1"
  resolve_proton_env "$pid" || return 1
  echo "[Ra3-Copilot] 检测到游戏 pid=$pid，开始注入（运行目录：$DIR）"
  run_injector "$pid"
  local i
  for i in $(seq 1 15); do
    if http_ping; then
      echo "[Ra3-Copilot] 注入成功，接口已应答（127.0.0.1:17832）"
      return 0
    fi
    sleep 0.5
  done
  echo "[Ra3-Copilot] 注入命令已返回，但接口暂未应答（游戏可能仍在加载）"
  return 1
}

do_unload() {
  local pid="${1:-}"
  if [ -z "$pid" ]; then
    pid="$(find_game_pid || true)"
  fi
  if [ -z "$pid" ]; then
    echo "[Ra3-Copilot] 游戏未运行，无需卸载"
    return 0
  fi

  # 优先走 HTTP /unload（快、不拉起额外 Wine 进程），随后轮询等待接口关闭
  if http_ping; then
    echo "[Ra3-Copilot] 正在卸载游戏内模块（pid=$pid）…"
    curl -fsS -m 3 -X POST http://127.0.0.1:17832/unload >/dev/null 2>&1 || true
    local i
    for i in $(seq 1 20); do
      if ! http_ping; then
        sleep 0.4
        echo "[Ra3-Copilot] 已卸载并还原游戏内存"
        return 0
      fi
      sleep 0.5
    done
    echo "[Ra3-Copilot] HTTP 卸载超时，尝试通过 injector.exe --unload 兜底…"
  fi

  run_injector "$pid" --unload || true
  return 0
}

cmd="${1:-watch}"

case "$cmd" in
  ping)
    curl -sS -m 3 http://127.0.0.1:17832/ping && echo || { echo "接口无应答（DLL 未注入或游戏未进对局）"; exit 1; }
    exit 0
    ;;
  status)
    pid="$(find_game_pid || true)"
    if [ -z "$pid" ]; then
      echo "游戏进程：未运行"
      exit 0
    fi
    echo "游戏进程：运行中（pid=$pid）"
    if http_ping; then
      echo "修改器状态：已注入（127.0.0.1:17832 在线）"
    else
      echo "修改器状态：未注入或尚未就绪"
    fi
    exit 0
    ;;
  inject)
    pid="$(find_game_pid || true)"
    [ -n "$pid" ] || { echo "没找到运行中的 RA3_1.12.game（先启动游戏）"; exit 1; }
    do_inject "$pid"
    exit $?
    ;;
  unload)
    do_unload ""
    exit $?
    ;;
  launch)
    shift
    [ "$#" -gt 0 ] || { echo "用法: $0 launch <命令...>（Steam 启动项写 ... launch %command%）"; exit 1; }
    (
      pid=""
      for _ in $(seq 1 "${RA3_WAIT_SECS:-180}"); do
        pid="$(find_game_pid || true)"
        if [ -n "$pid" ]; then break; fi
        sleep 1
      done
      [ -n "$pid" ] || { echo "等待 RA3_1.12.game 超时"; exit 1; }
      sleep 2
      "$SELF" inject
    ) >"$XDG_STATE/inject-launch.log" 2>&1 &
    exec "$@"
    ;;
  watch)
    WATCH_CLEANED=0
    LAST_PID=""
    FAIL_COUNT=0
    cleanup_watch() {
      if [ "$WATCH_CLEANED" -eq 1 ]; then return; fi
      WATCH_CLEANED=1
      echo ""
      echo "[Ra3-Copilot] 正在退出监听模式，检查是否需要取消注入…"
      local cur_pid
      cur_pid="$(find_game_pid || true)"
      if [ -n "$cur_pid" ] && http_ping; then
        do_unload "$cur_pid" || true
      fi
      echo "[Ra3-Copilot] 已退出（游戏目录零残留）"
    }
    trap cleanup_watch EXIT
    trap 'exit 0' INT TERM HUP

    echo "[Ra3-Copilot] 监听已启动（运行目录：$DIR）"
    echo "[Ra3-Copilot] 检测到 RA3_1.12.game 将自动注入；按 Ctrl+C 或关闭窗口时自动取消注入。"

    while true; do
      pid="$(find_game_pid || true)"
      if [ -z "$pid" ]; then
        if [ -n "$LAST_PID" ]; then
          echo "[Ra3-Copilot] 游戏已退出（原 pid=$LAST_PID），继续等待下次启动…"
          LAST_PID=""
          FAIL_COUNT=0
        fi
        sleep 1.5
        continue
      fi

      if [ "$pid" != "$LAST_PID" ]; then
        LAST_PID="$pid"
        FAIL_COUNT=0
        if http_ping; then
          echo "[Ra3-Copilot] 检测到游戏 pid=$pid，修改器已在运行"
        else
          sleep 2
          # 确认进程仍在
          if [ "$(find_game_pid || true)" = "$pid" ]; then
            if do_inject "$pid"; then
              FAIL_COUNT=0
            else
              FAIL_COUNT=$((FAIL_COUNT + 1))
            fi
          fi
        fi
      elif ! http_ping && [ "$FAIL_COUNT" -lt 3 ]; then
        sleep 4
        if [ "$(find_game_pid || true)" = "$pid" ] && ! http_ping; then
          if do_inject "$pid"; then
            FAIL_COUNT=0
          else
            FAIL_COUNT=$((FAIL_COUNT + 1))
            if [ "$FAIL_COUNT" -ge 3 ]; then
              echo "[Ra3-Copilot] 连续 3 次注入未应答，暂停对 pid=$pid 自动重试（重启游戏将恢复）"
            fi
          fi
        fi
      fi
      sleep 1.5
    done
    ;;
  *)
    echo "未知命令: $cmd（支持: watch | inject | unload | status | ping | launch）"
    exit 1
    ;;
esac
