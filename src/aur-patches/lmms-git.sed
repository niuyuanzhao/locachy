# Build AUR lmms-git with native LV2 support (lilv in depends so CMake enables
# LMMS_HAVE_LV2 before extras are installed).
s/^depends=(\(.*\))$/depends=(\1 'lilv')/
