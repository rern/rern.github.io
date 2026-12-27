## Cross-compile on Manjaro
_(not on RPi)_
- Script:
```sh
bash <( curl -L https://github.com/rern/rern.github.io/raw/refs/heads/main/PKGBUILD/0-+R/linux-rpi-legacy/build_linux-rpi-legacy.sh )`
```
- Command:
```sh
pacman -S --needed base-devel bc bison flex dtc git openssl pahole

# GNU Toolchain
curl -LO https://gitlab.arm.com/api/v4/projects/tooling%2Fgnu-toolchains-for-arm/packages/generic/gnu-toolchain/15.3.rel2/arm-gnu-toolchain-15.3.rel2-x86_64-arm-none-linux-gnueabihf.tar.xz
bsdtar -xf arm-gnu-toolchain-15.3.rel2-x86_64-arm-none-linux-gnueabihf.tar.xz -C /opt
export PATH="/opt/arm-gnu-toolchain-15.3.rel2-x86_64-arm-none-linux-gnueabihf/bin:$PATH"
arm-none-linux-gnueabihf-gcc --version

mkdir -p ~/rpi-kernel-pkg
cd ~/rpi-kernel-pkg
curl -LO "https://github.com/rern/rern.github.io/raw/refs/heads/main/PKGBUILD/0-+R/linux-rpi-legacy/{PKGBUILD,linux-rpi-legacy.install}"

export PATH="/opt/arm-gnu-toolchain-15.3.rel2-x86_64-arm-none-linux-gnueabihf/bin:$PATH"
CARCH=armv6h PKGEXT='.pkg.tar.xz' makepkg -d
```
