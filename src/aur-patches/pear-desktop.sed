# The recipe builds with the Node.js that nodejs.org publishes, which needs
# libatomic. A new Arch system does not have it any more: since base 3-4 it
# brings libgcc instead of all of gcc-libs. Drop this once the AUR's recipe
# names libatomic itself.
s/^makedepends=(/&'libatomic' /
