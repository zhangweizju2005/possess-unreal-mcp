#!/usr/bin/env bash
# Source this file to configure the UE 5.8.4 Linux ARM64 (dgx-spark-arm64)
# toolchain environment used by UnrealBuildTool (UBT) and editor tools.
#
# Usage:
#   source tools/ubt_env.sh
#   ubt_build "SparkMHEditor Linux Development"
#
# Overridable environment variables:
#   UE_ENGINE  engine checkout (default: /opt/UnrealEngine)
#   UE_WORK    work root holding cache/toolchain (default: /home/cngc209/ue-arm64-work)
#   UE_PROJECT project file (default: $UE_WORK/SparkMH/SparkMH.uproject)
#   UE_JOBS    max parallel actions (default: 20)
#   UE_LOGS    log directory (default: $UE_WORK/logs)
: "${UE_ENGINE:=/opt/UnrealEngine}"
: "${UE_WORK:=/home/cngc209/ue-arm64-work}"
: "${UE_PROJECT:=$UE_WORK/SparkMH/SparkMH.uproject}"
: "${UE_JOBS:=20}"
: "${UE_LOGS:=$UE_WORK/logs}"
UE_ENGINE=$(cd "$UE_ENGINE" && pwd)
UE_WORK=$(cd "$UE_WORK" && pwd)
mkdir -p "$UE_LOGS"

_ue_cache="$UE_WORK/cache"
export UE_ENGINE UE_WORK UE_PROJECT UE_JOBS UE_LOGS
export HOME="$_ue_cache/home"
export XDG_CONFIG_HOME="$_ue_cache/xdg-config"
export XDG_DATA_HOME="$_ue_cache/xdg-data"
export XDG_CACHE_HOME="$_ue_cache/xdg-cache"
export DOTNET_ROOT="$UE_WORK/dotnet"
export UE_USE_SYSTEM_DOTNET=1
export DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_NOLOGO=1
export DOTNET_CLI_HOME="$_ue_cache/dotnet-home"
export NUGET_PACKAGES="$_ue_cache/nuget"
export LINUX_MULTIARCH_ROOT="$_ue_cache/linux-sdk"
export UE_PYTHON_DIR="$_ue_cache/third-party/python3"
export UE_FBX_STUB_DIR="$_ue_cache/fbx-stub"
export PATH="$UE_WORK/dotnet:$_ue_cache/clang/bin:$PATH"

# Build $1 (target + platform + config, e.g. "SparkMHEditor Linux Development")
# through UBT. Logs go to $UE_LOGS/ubt-<timestamp>.log; returns UBT's exit code.
ubt_build() {
    local target="${1:-SparkMHEditor Linux Development}"
    shift || true
    local log="${UBT_LOG:-$UE_LOGS/ubt-$(date +%Y%m%d-%H%M%S).log}"
    echo "[ubt_env] target='$target' project='$UE_PROJECT' log='$log'"
    "$UE_ENGINE/Engine/Build/BatchFiles/Linux/Build.sh" \
        -Target="$target" \
        -Project="$UE_PROJECT" \
        -NoUBA \
        -UBARootDir="$_ue_cache/uba" \
        -MaxParallelActions="$UE_JOBS" \
        "$@" 2>&1 | tee "$log"
    local rc=${PIPESTATUS[0]}
    echo "[ubt_env] UBT exit=$rc log='$log'"
    return "$rc"
}

# Convenience: return the log path of the build called ubt_build.
ubt_last_log() {
    ls -t "$UE_LOGS"/ubt-*.log 2>/dev/null | head -n 1
}
