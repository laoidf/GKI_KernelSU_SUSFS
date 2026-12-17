#!/usr/bin/env bash
# Apply the built-in read-only ESP memory driver (wd_esp_ro) to a synced
# GKI kernel tree.
#
# Usage:
#   scripts/apply_wd_esp.sh <repo_root> <kernel_root>
#
# Required env (already exported by build.yml):
#   DEFCONFIG  - path to the build defconfig (e.g. .../common/arch/arm64/configs/gki_defconfig)
#
# Idempotent: safe to run more than once.
set -euo pipefail

REPO_ROOT="${1:-${GITHUB_WORKSPACE:-}}"
KERNEL_ROOT="${2:-${KERNEL_ROOT:-}}"

if [ -z "$REPO_ROOT" ] || [ -z "$KERNEL_ROOT" ]; then
	echo "::error::usage: $0 <repo_root> <kernel_root>" >&2
	exit 1
fi

SRC_DIR="$REPO_ROOT/wd_esp"
COMMON_DIR="$KERNEL_ROOT/common"
DRV_DIR="$COMMON_DIR/drivers/wd_esp"

for f in wd_esp_ro.c Kconfig Makefile; do
	if [ ! -f "$SRC_DIR/$f" ]; then
		echo "::error::missing driver source: $SRC_DIR/$f" >&2
		exit 1
	fi
done

if [ ! -d "$COMMON_DIR/drivers" ]; then
	echo "::error::kernel tree not found: $COMMON_DIR/drivers" >&2
	exit 1
fi

# 1) Install driver source.
mkdir -p "$DRV_DIR"
install -m 0644 "$SRC_DIR/wd_esp_ro.c" "$DRV_DIR/wd_esp_ro.c"
install -m 0644 "$SRC_DIR/Kconfig"     "$DRV_DIR/Kconfig"
install -m 0644 "$SRC_DIR/Makefile"    "$DRV_DIR/Makefile"
if [ -f "$SRC_DIR/README.md" ]; then
	install -m 0644 "$SRC_DIR/README.md" "$DRV_DIR/README.md"
fi

# 2) Hook Kconfig (insert before the top-level endmenu, i.e. last endmenu).
if ! grep -q 'source "drivers/wd_esp/Kconfig"' "$COMMON_DIR/drivers/Kconfig"; then
	line=$(grep -n '^endmenu$' "$COMMON_DIR/drivers/Kconfig" | tail -n 1 | cut -d: -f1 || true)
	if [ -z "${line:-}" ]; then
		echo "::error::cannot find endmenu in $COMMON_DIR/drivers/Kconfig" >&2
		exit 1
	fi
	sed -i "${line}i source \"drivers/wd_esp/Kconfig\"" "$COMMON_DIR/drivers/Kconfig"
fi
grep -q 'source "drivers/wd_esp/Kconfig"' "$COMMON_DIR/drivers/Kconfig"

# 3) Hook Makefile.
#    Use an unconditional obj-y entry: Kleaf's GKI "trim" step can drop new
#    CONFIG_*=y entries from the defconfig fragment (observed in run
#    49995706052: the fragment contained CONFIG_WD_ESP_RO=y but the driver
#    did not end up in the Image).  obj-y makes the build independent of
#    whether CONFIG_WD_ESP_RO survives into the final .config.
if ! grep -q 'wd_esp/' "$COMMON_DIR/drivers/Makefile"; then
	printf '\nobj-y += wd_esp/\n' >> "$COMMON_DIR/drivers/Makefile"
fi
grep -q 'wd_esp/' "$COMMON_DIR/drivers/Makefile"

# 4) Enable the driver in the build defconfig.
#    IMPORTANT: this must run AFTER build.yml's "备份基准 defconfig" step
#    (which creates $DEFCONFIG.orig) so that the bazel defconfig fragment
#    diff at compile time picks up CONFIG_WD_ESP_RO=y.
if [ -n "${DEFCONFIG:-}" ] && [ -f "$DEFCONFIG" ]; then
	if ! grep -q '^CONFIG_WD_ESP_RO=y$' "$DEFCONFIG"; then
		printf '\nCONFIG_WD_ESP_RO=y\n' >> "$DEFCONFIG"
	fi
	grep -q '^CONFIG_WD_ESP_RO=y$' "$DEFCONFIG"
elif [ -n "${DEFCONFIG:-}" ]; then
	echo "::error::DEFCONFIG not found: $DEFCONFIG" >&2
	exit 1
else
	echo "::warning::DEFCONFIG not set; driver sources installed but configuration not enabled" >&2
fi

echo "wd_esp_ro: installed into $DRV_DIR and enabled (CONFIG_WD_ESP_RO=y)"
echo "--- wd_esp hooks ---"
grep -n 'wd_esp' "$COMMON_DIR/drivers/Kconfig" "$COMMON_DIR/drivers/Makefile" || true
ls -la "$DRV_DIR"
