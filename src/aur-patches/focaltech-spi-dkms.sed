# LOCachy installs matching kernel headers for the active boot_kernel when
# DKMS is required, rather than forcing stock linux-headers on other kernels.
s/[[:space:]]*'linux-headers'//
