#!/bin/bash
#
# DaxFS CXL 3.0 Shared Memory Setup Script
#
# Configures /dev/dax0.0 as a shared DaxFS filesystem between
# this host (192.168.100.10) and peer host (192.168.100.11).
#
# Usage:
#   Host A (192.168.100.10): ./setup_cxl_shared.sh init
#   Host B (192.168.100.11): ./setup_cxl_shared.sh join
#
# The 'init' host creates the filesystem; 'join' just mounts it.
#

set -e

DAX_DEVICE="/dev/dax0.0"
MOUNT_POINT="/mnt/daxfs"
MODULE_DIR="$(cd "$(dirname "$0")" && pwd)"

LOCAL_IP="192.168.100.10"
PEER_IP="192.168.100.11"

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

info()  { echo -e "${GREEN}[INFO]${NC} $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC} $*"; }
error() { echo -e "${RED}[ERROR]${NC} $*"; exit 1; }

# Get DAX device info
get_dax_info() {
    if [ ! -c "$DAX_DEVICE" ]; then
        error "$DAX_DEVICE does not exist"
    fi

    DAX_SIZE=$(cat /sys/bus/dax/devices/dax0.0/size 2>/dev/null)
    DAX_PHYS=$(cat /sys/bus/dax/devices/dax0.0/resource 2>/dev/null)

    if [ -z "$DAX_SIZE" ] || [ -z "$DAX_PHYS" ]; then
        error "Cannot read DAX device info from sysfs"
    fi

    info "DAX device: $DAX_DEVICE"
    info "  Physical address: $DAX_PHYS"
    info "  Size: $DAX_SIZE bytes ($(echo "scale=1; $DAX_SIZE / 1048576" | bc) MB)"
}

# Build kernel module and tools
build() {
    info "Building DaxFS..."
    cd "$MODULE_DIR"

    # Build kernel module
    if [ -d "/lib/modules/$(uname -r)/build" ]; then
        make module 2>&1 | tail -5
        if [ ! -f daxfs.ko ]; then
            error "Kernel module build failed"
        fi
        info "Kernel module: daxfs.ko built"
    else
        warn "Kernel headers not found, skipping module build"
    fi

    # Build tools (no uuid dependency for simplicity)
    gcc -O2 -Wall -o tools/mkdaxfs tools/mkdaxfs.c 2>&1 || \
        warn "mkdaxfs build failed (may need libuuid-dev)"
    gcc -O2 -Wall -o tools/daxfs-inspect tools/daxfs-inspect.c 2>&1 || \
        warn "daxfs-inspect build failed"
    gcc -O2 -Wall -o tools/daxfs-test tools/daxfs-test.c -lpthread 2>&1 || \
        warn "daxfs-test build failed"

    info "Tools built"
}

# Load kernel module
load_module() {
    if lsmod | grep -q "^daxfs"; then
        info "DaxFS module already loaded"
        return
    fi

    if [ ! -f "$MODULE_DIR/daxfs.ko" ]; then
        error "daxfs.ko not found. Run: $0 build"
    fi

    insmod "$MODULE_DIR/daxfs.ko"
    info "DaxFS module loaded"
}

# Create filesystem (init host only)
create_fs() {
    info "Creating DaxFS on $DAX_DEVICE..."

    if [ ! -x "$MODULE_DIR/tools/mkdaxfs" ]; then
        error "mkdaxfs not found. Run: $0 build"
    fi

    "$MODULE_DIR/tools/mkdaxfs" -d "$DAX_DEVICE" -m 2 \
        -b 65536 -c 4096

    info "DaxFS created"

    # Verify
    "$MODULE_DIR/tools/daxfs-inspect" "$DAX_DEVICE"
}

# Mount filesystem
mount_fs() {
    mkdir -p "$MOUNT_POINT"

    if mountpoint -q "$MOUNT_POINT" 2>/dev/null; then
        warn "$MOUNT_POINT already mounted"
        return
    fi

    # Mount with physical address and size
    local phys_dec=$((DAX_PHYS))
    mount -t daxfs none "$MOUNT_POINT" \
        -o "phys=$phys_dec,size=$DAX_SIZE"

    info "DaxFS mounted at $MOUNT_POINT"
    info "  phys=$DAX_PHYS size=$DAX_SIZE"
}

# Unmount and cleanup
cleanup() {
    if mountpoint -q "$MOUNT_POINT" 2>/dev/null; then
        umount "$MOUNT_POINT"
        info "Unmounted $MOUNT_POINT"
    fi

    if lsmod | grep -q "^daxfs"; then
        rmmod daxfs
        info "DaxFS module unloaded"
    fi
}

# Run coherency test
test_coherency() {
    info "Running CXL coherency test..."

    if [ ! -x "$MODULE_DIR/tools/daxfs-test" ]; then
        error "daxfs-test not found. Run: $0 build"
    fi

    local role="${1:-all}"
    local host_id="${2:-1}"

    "$MODULE_DIR/tools/daxfs-test" -d "$DAX_DEVICE" -r "$role" -H "$host_id" -t 4
}

# Verify peer connectivity
check_peer() {
    info "Checking peer connectivity..."

    if ping -c 1 -W 2 "$PEER_IP" >/dev/null 2>&1; then
        info "Peer $PEER_IP is reachable"
    else
        warn "Peer $PEER_IP is not reachable"
    fi
}

# Deploy to peer host
deploy_to_peer() {
    info "Deploying DaxFS to peer $PEER_IP..."

    # Copy source
    rsync -avz --exclude='*.ko' --exclude='*.o' --exclude='*.mod*' \
        "$MODULE_DIR/" "root@$PEER_IP:$MODULE_DIR/"

    info "Source deployed. On peer host, run:"
    info "  cd $MODULE_DIR && ./setup_cxl_shared.sh join"
}

# Status
status() {
    echo "=== DaxFS Status ==="

    # Module
    if lsmod | grep -q "^daxfs"; then
        echo "Module: loaded"
        lsmod | grep daxfs
    else
        echo "Module: not loaded"
    fi

    # Mount
    if mountpoint -q "$MOUNT_POINT" 2>/dev/null; then
        echo "Mount: $MOUNT_POINT (mounted)"
        df -h "$MOUNT_POINT"
    else
        echo "Mount: not mounted"
    fi

    # DAX device
    if [ -c "$DAX_DEVICE" ]; then
        echo "DAX device: $DAX_DEVICE"
        echo "  Size: $(cat /sys/bus/dax/devices/dax0.0/size 2>/dev/null) bytes"
        echo "  Phys: $(cat /sys/bus/dax/devices/dax0.0/resource 2>/dev/null)"
    else
        echo "DAX device: not found"
    fi

    # Peer
    if ping -c 1 -W 1 "$PEER_IP" >/dev/null 2>&1; then
        echo "Peer ($PEER_IP): reachable"
    else
        echo "Peer ($PEER_IP): not reachable"
    fi

    # Inspect filesystem if device exists
    if [ -c "$DAX_DEVICE" ] && [ -x "$MODULE_DIR/tools/daxfs-inspect" ]; then
        echo ""
        "$MODULE_DIR/tools/daxfs-inspect" "$DAX_DEVICE" 2>/dev/null || true
    fi
}

# ---- Main ----
case "${1:-help}" in
    init)
        # Initialize host: build, create FS, load module, mount
        get_dax_info
        build
        create_fs
        load_module
        mount_fs
        check_peer
        info ""
        info "=== DaxFS initialized ==="
        info "Mount point: $MOUNT_POINT"
        info "DAX phys: $DAX_PHYS, size: $DAX_SIZE"
        info ""
        info "On peer host ($PEER_IP), run:"
        info "  ./setup_cxl_shared.sh join"
        ;;

    join)
        # Join host: build, load module, mount (FS already created by init host)
        get_dax_info
        build
        load_module
        mount_fs
        info ""
        info "=== DaxFS joined ==="
        info "Shared filesystem mounted at $MOUNT_POINT"
        ;;

    build)
        build
        ;;

    mount)
        get_dax_info
        load_module
        mount_fs
        ;;

    umount|unmount)
        cleanup
        ;;

    test)
        get_dax_info
        test_coherency "${2:-all}" "${3:-1}"
        ;;

    deploy)
        deploy_to_peer
        ;;

    status)
        status
        ;;

    inspect)
        if [ -x "$MODULE_DIR/tools/daxfs-inspect" ]; then
            "$MODULE_DIR/tools/daxfs-inspect" "$DAX_DEVICE"
        else
            error "daxfs-inspect not built. Run: $0 build"
        fi
        ;;

    help|*)
        echo "DaxFS CXL 3.0 Shared Memory Setup"
        echo ""
        echo "Usage: $0 <command> [args]"
        echo ""
        echo "Commands:"
        echo "  init          Create FS + load module + mount (run on first host)"
        echo "  join          Load module + mount existing FS (run on second host)"
        echo "  build         Build kernel module and tools"
        echo "  mount         Load module and mount"
        echo "  umount        Unmount and unload module"
        echo "  test [role]   Run CXL coherency test (role: all/writer/reader/overlay/lock/pcache)"
        echo "  deploy        Deploy source to peer host ($PEER_IP)"
        echo "  status        Show current status"
        echo "  inspect       Inspect DaxFS on $DAX_DEVICE"
        echo "  help          Show this help"
        echo ""
        echo "Dual-host setup:"
        echo "  Host A ($LOCAL_IP): $0 init"
        echo "  Host B ($PEER_IP): $0 join"
        ;;
esac
