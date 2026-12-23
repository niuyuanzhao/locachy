# The AUR's tree-sitter-cpp is C source that makepkg compiles for the machine,
# but its recipe names x86_64 alone, and pikaur refuses it on any other
# architecture. This names aarch64 as well, after whatever the recipe says, so
# that a change of its arch= line never stops a build; drop it once the AUR
# names aarch64.
$a\
[[ " ${arch[*]} " == *" aarch64 "* ]] || arch+=('aarch64') # LOCachy: compiled from source
