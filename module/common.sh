#!/system/bin/sh
# Shared functions for NoMount's scripts

NOMOUNT_DATA="/data/adb/nomount"
LOADER="$MODDIR/bin/nm"
BOOT_SEMAPHORE="$NOMOUNT_DATA/.booting"
PROP_FILE="$MODDIR/module.prop"
BASE_DESC="基于 VFS 重定向的元模块"

klog()      { echo "<6>nomount: $*" > /dev/kmsg; }
klogwarn()  { echo "<4>nomount: $*" > /dev/kmsg; }
klogerr()   { echo "<3>nomount: $*" > /dev/kmsg; }

try() {
    local out
    out=$("$@" 2>&1) && return 0
    klogerr "$1 failed: $(echo "$out" | head -n 3 | tr '\n' ' ')"
    return 1
}

disable_module() {
    touch "$NOMOUNT_DATA/disable"
    sed -i "s|^description=.*|description=[$1] \\\\n$BASE_DESC|" "$PROP_FILE"
    rm -f "$BOOT_SEMAPHORE"
}

find_root_insmod() {
    local cmd
    for cmd in ksud apd; do
        if command -v "$cmd" >/dev/null 2>&1 && "$cmd" -h 2>&1 | grep -qE '(^|[[:space:]])insmod([[:space:]]|$)'; then
            echo "$cmd"
            return
        fi
    done
}

load_ko() {
    local root_cmd
    root_cmd=$(find_root_insmod)

    if [ -n "$root_cmd" ]; then
        if try "$root_cmd" insmod "$1" && "$LOADER" version >/dev/null 2>&1; then
            return 0
        fi
        klogwarn "$root_cmd path failed, falling back to lkmloader"
        rmmod nomount 2>/dev/null
    fi

    if ! { try "$MODDIR/lkm/lkmloader" "$1" && "$LOADER" version >/dev/null 2>&1; }; then
        klogerr "lkmloader failed; LKM not loaded"
        return 1
    fi
    return 0
}

_lock_acquire() {
    local n=0
    command exec 9>>"$1" || return 1
    until "$LOADER" --try-lock <&9; do
        if [ "$?" -ne 1 ] || [ "$((n += 1))" -ge "$2" ]; then
            _lock_release
            return 1
        fi
        sleep 1
    done
}

_lock_release() { exec 9>&-; }

BOOTLOOP_MAX=3

bootloop_check() {
    if ! _lock_acquire "$NOMOUNT_DATA/.boot.flock" 15; then
        klogerr "failed to acquire boot lock"
        return 1
    fi

    if [ -f "$NOMOUNT_DATA/disable" ]; then
        _lock_release
        return 1
    fi

    local current="" prev="" count=""
    IFS= read -r current 2>/dev/null < /proc/sys/kernel/random/boot_id
    if [ -z "$current" ]; then
        current=$(grep '^btime ' /proc/stat 2>/dev/null | cut -d' ' -f2)
        current="fallback-${current:-unknown}"
    fi

    if [ -s "$BOOT_SEMAPHORE" ]; then
        { IFS= read -r prev; IFS= read -r count; } 2>/dev/null < "$BOOT_SEMAPHORE"
        [ -n "$prev" ] || prev="MISSING"
        if [ "$prev" = "$current" ]; then
            _lock_release
            return 0
        fi
    fi

    if [ -n "$prev" ]; then
        case "$count" in
            ''|*[!0-9]*) count=0 ;;
        esac
        count=$((count + 1))
        if [ "$count" -ge "$BOOTLOOP_MAX" ]; then
            klogerr "Bootloop detected (prev=$prev current=$current count=$count/$BOOTLOOP_MAX)"
            disable_module "🚨 Bootloop Prevented"
            _lock_release
            return 1
        fi
        klogwarn "Unclean boot detected (prev=$prev current=$current count=$count/$BOOTLOOP_MAX), allowing boot"
        printf '%s\n%s\n' "$current" "$count" > "$BOOT_SEMAPHORE"
    else
        klog "NoMount module boot log started"
        printf '%s\n%s\n' "$current" "0" > "$BOOT_SEMAPHORE"
    fi

    _lock_release
    return 0
}

ensure_lkm_loaded() {
    "$LOADER" version >/dev/null 2>&1 && return 0

    if ! _lock_acquire "$NOMOUNT_DATA/.lkm.flock" 60; then
        klogerr "failed to acquire LKM lock"
        return 1
    fi

    if "$LOADER" version >/dev/null 2>&1; then
        _lock_release
        return 0
    fi

    klog "Loading LKM..."
    if ! load_ko "$MODDIR/lkm/nomount.ko"; then
        klogerr "LKM load failed."
        _lock_release
        return 1
    fi
    klog "LKM loaded and initialized correctly."
    _lock_release
    return 0
}

preflight_or_exit() {
    [ -d "$NOMOUNT_DATA" ] || mkdir -p "$NOMOUNT_DATA"

    if [ -f "$NOMOUNT_DATA/disable" ]; then
        klog "SKIPPED initialization, safe mode active"
        exit 0
    fi

    bootloop_check || exit 1

    if ! ensure_lkm_loaded; then
        disable_module "❌ Kernel not patched or module failed to load"
        exit 1
    fi
}
