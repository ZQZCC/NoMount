#!/system/bin/sh
MODDIR=${0%/*}
. "$MODDIR/common.sh"

if [ -f "$BOOT_SEMAPHORE" ]; then
    grep -qFx "description=$BASE_DESC" "$PROP_FILE" || sed -i "s|^description=.*|description=$BASE_DESC|" "$PROP_FILE"
    rm -f "$BOOT_SEMAPHORE"
    klog "boot completed safely."
fi

exit 0
