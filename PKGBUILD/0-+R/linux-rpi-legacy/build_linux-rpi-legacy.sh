#!/usr/bin/env bash
set -euo pipefail

TOOLCHAIN_VER="15.3.rel2"
TOOLCHAIN_DIR="/opt/arm-gnu-toolchain-${TOOLCHAIN_VER}-x86_64-arm-none-linux-gnueabihf"
WORKDIR="$HOME/rpi-kernel-pkg"

# build packages
pkgs='base-devel bc bison flex dtc git openssl pahole'
pacman -Q $pkgs &> /dev/null && INSTALLED=1
if [[ $USER == root ]]; then
	[[ ! $INSTALLED ]] && pacman -Sy --needed --noconfirm $pkgs
	echo Run again as normal user, not root.
	exit
#------------------------------------------------------------------------
elif [[ ! $INSTALLED ]]; then
	echo Packages needed: pacman -Sy --needed $pkgs
	exit
#------------------------------------------------------------------------
fi

# 1. Install toolchain if missing
if [[ ! -d "$TOOLCHAIN_DIR" ]]; then
  echo "==> Downloading Arm GNU Toolchain ${TOOLCHAIN_VER}..."
  TARBALL="arm-gnu-toolchain-${TOOLCHAIN_VER}-x86_64-arm-none-linux-gnueabihf.tar.xz"
  curl -LO "https://gitlab.arm.com/api/v4/projects/tooling%2Fgnu-toolchains-for-arm/packages/generic/gnu-toolchain/${TOOLCHAIN_VER}/${TARBALL}"
  sudo tar -xf "$TARBALL" -C /opt
  rm -f "$TARBALL"
fi

export PATH="${TOOLCHAIN_DIR}/bin:${PATH}"

# 2. Prepare build directory
rm -rf "$WORKDIR/src" "$WORKDIR/pkg"
mkdir -p "$WORKDIR"
cd "$WORKDIR"

# 3. Write PKGBUILD
cat > PKGBUILD <<'EOF'
pkgname=linux-rpi-legacy
pkgver=6.18
pkgrel=1
pkgdesc="Linux kernel and bootloader firmware for Raspberry Pi 1 / Zero (armv6h)"
arch=('armv6h')
url="https://github.com/raspberrypi/linux"
license=('GPL-2.0-only')
depends=('coreutils' 'kmod')
provides=('raspberrypi-bootloader')
conflicts=('raspberrypi-bootloader')
replaces=('raspberrypi-bootloader')
options=('!strip')
install=$pkgname.install

_fw_url="https://raw.githubusercontent.com/raspberrypi/firmware/master/boot"
source=(
  "linux-rpi-6.18.y.tar.gz::https://github.com/raspberrypi/linux/archive/refs/heads/rpi-6.18.y.tar.gz"
  "$_fw_url/bootcode.bin"
  "$_fw_url/start.elf"
  "$_fw_url/start_cd.elf"
  "$_fw_url/start_x.elf"
  "$_fw_url/fixup.dat"
  "$_fw_url/fixup_cd.dat"
  "$_fw_url/fixup_x.dat"
)
sha256sums=('SKIP' 'SKIP' 'SKIP' 'SKIP' 'SKIP' 'SKIP' 'SKIP' 'SKIP')

_make_args=(
  ARCH=arm
  CROSS_COMPILE=arm-none-linux-gnueabihf-
)

pkgver() {
  cd linux-rpi-6.18.y
  make -s "${_make_args[@]}" kernelversion
}

prepare() {
  cd linux-rpi-6.18.y
  make "${_make_args[@]}" bcmrpi_defconfig

  ./scripts/config --disable LOCALVERSION_AUTO
  ./scripts/config --set-str LOCALVERSION "-${pkgrel}-rpi-legacy-ARCH"
  ./scripts/config --module NTFS3_FS
  ./scripts/config --module HFSPLUS_FS
  make "${_make_args[@]}" olddefconfig
}

build() {
  cd linux-rpi-6.18.y
  make "${_make_args[@]}" -j"$(nproc)" zImage modules dtbs
}

package() {
  install -Dm644 "$srcdir"/{bootcode.bin,start.elf,start_cd.elf,start_x.elf,fixup.dat,fixup_cd.dat,fixup_x.dat} -t "$pkgdir/boot/"

  cd linux-rpi-6.18.y
  local kernver
  kernver=$(make -s "${_make_args[@]}" kernelrelease)

  install -Dm644 arch/arm/boot/zImage "$pkgdir/boot/kernel.img"
  install -Dm644 arch/arm/boot/dts/broadcom/bcm2708-*.dtb -t "$pkgdir/boot/"
  install -Dm644 arch/arm/boot/dts/overlays/*.dtb* -t "$pkgdir/boot/overlays/"
  install -Dm644 arch/arm/boot/dts/overlays/README "$pkgdir/boot/overlays/README"

  make "${_make_args[@]}" INSTALL_MOD_PATH="$pkgdir/usr" DEPMOD=/doesnt/exist modules_install
  rm -f "$pkgdir/usr/lib/modules/$kernver"/{source,build}

  sed -i "s/^_kernver=.*/_kernver='$kernver'/" "$startdir/$pkgname.install"
}
EOF

# 4. Write .install hook
cat > linux-rpi-legacy.install <<'EOF'
_kernver=''

_restore_boot_configs() {
  local f
  for f in config.txt cmdline.txt; do
    if [[ -f /boot/$f.pacsave && ! -f /boot/$f ]]; then
      mv "/boot/$f.pacsave" "/boot/$f"
      echo "==> Restored /boot/$f from $f.pacsave"
    fi
  done
}

post_install() {
  _restore_boot_configs
  depmod "$_kernver"
}

post_upgrade() {
  _restore_boot_configs
  depmod "$_kernver"
}
EOF

# 5. Build package
CARCH=armv6h PKGEXT='.pkg.tar.xz' makepkg -d -f

echo ""
echo "==> Done! Package built:"
ls -lh "$WORKDIR"/linux-rpi-legacy-*.pkg.tar.xz
