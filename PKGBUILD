# Maintainer: Tiyea <tiyea.ev@gmail.com>
pkgname=hintbox
pkgver=0.1.0.r0.g3d7d92c
pkgrel=1
pkgdesc='Accessible-control hints for Wayland and Hyprland'
arch=('x86_64')
url='https://github.com/Tiyea/hintbox'
license=('MIT' 'custom')
depends=('at-spi2-core' 'cairo' 'glib2' 'hyprland' 'libxkbcommon' 'python' 'wayland')
makedepends=('gcc' 'make' 'pkgconf' 'wayland' 'at-spi2-core' 'glib2' 'cairo' 'libxkbcommon')
_commit='3d7d92c652eec03548a5b663f363958d95683d1f'
source=("$pkgname-$pkgver.tar.gz::https://github.com/Tiyea/hintbox/archive/$_commit.tar.gz")
sha256sums=('bc2c95299b3ac16e82406d2d2ab1cb4ba83d0ac54ebdbea86722fece55403785')

build() {
  make -C "$srcdir/hintbox-$_commit" \
    CFLAGS="$CFLAGS $(pkg-config --cflags atspi-2 glib-2.0 gio-2.0)"
}

package() {
  local _srcdir="$srcdir/hintbox-$_commit"
  install -Dm755 "$_srcdir/hintbox" "$pkgdir/usr/bin/hintbox"
  install -Dm755 "$_srcdir/hintbox-focused-pids" "$pkgdir/usr/bin/hintbox-focused-pids"
  install -Dm644 "$_srcdir/LICENSE" "$pkgdir/usr/share/licenses/$pkgname/LICENSE"
  install -d "$pkgdir/usr/share/licenses/$pkgname/protocols"
  install -m644 "$_srcdir"/protocols/*.xml "$pkgdir/usr/share/licenses/$pkgname/protocols/"
}
