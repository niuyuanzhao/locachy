/* The TPM node the TPM 1.2 token plugin unseals with: the token's recorded
 * tpm_device (tpm and digits, nothing else), or with none recorded the first
 * TPM sysfs lists by name whose tpm_version_major is 1, as locachy-tpm finds
 * it; never an environment variable. Fixture sysfs and /dev in a scratch
 * directory: no TPM is opened.
 * test-token-tpm12 NEW_DIRECTORY (build with libcryptsetup, json-c, libcrypto). */
#define TPM12_SYSFS "sys/class/tpm"
#define TPM12_DEV "dev"
#include "../progs/token-tpm12.c"

#include <assert.h>
#include <sys/stat.h>

static void tpm(const char *name, const char *major)
{
    char path[128];
    snprintf(path, sizeof path, TPM12_SYSFS "/%s", name);
    assert(mkdir(path, 0755) == 0);
    if (!major) return;
    snprintf(path, sizeof path, TPM12_SYSFS "/%s/tpm_version_major", name);
    FILE *f = fopen(path, "w");
    assert(f && fputs(major, f) >= 0 && fclose(f) == 0);
}

int main(int argc, char **argv)
{
    char path[64];
    assert(argc == 2 && mkdir(argv[1], 0700) == 0 && chdir(argv[1]) == 0);
    setvbuf(stdout, NULL, _IOLBF, 0);
    assert(tpm12_device(NULL, path, sizeof path) == -ENODEV);
    assert(mkdir("sys", 0755) == 0 && mkdir("sys/class", 0755) == 0 && mkdir(TPM12_SYSFS, 0755) == 0);
    tpm("tpm0", "2\n");
    assert(tpm12_device(NULL, path, sizeof path) == -ENODEV);
    puts("PASS no TPM 1.2 (none, or only a TPM 2.0): no node, nothing guessed");

    tpm("tpm2", "1\n");
    tpm("tpm10", " 1 \n");
    tpm("tpmx", "1\n");
    tpm("tpm3", NULL);
    setenv("LOCACHY_TPM_DEV", "/dev/null", 1);
    assert(tpm12_device(NULL, path, sizeof path) == 0 && strcmp(path, TPM12_DEV "/tpm10") == 0);
    puts("PASS no recorded node: the first TPM 1.2 by name (tpm10 before tpm2, as locachy-tpm sorts), "
         "not tpmx, not LOCACHY_TPM_DEV");

    assert(tpm12_device("tpm2", path, sizeof path) == 0 && strcmp(path, TPM12_DEV "/tpm2") == 0);
    assert(tpm12_device("tpm7", path, sizeof path) == 0 && strcmp(path, TPM12_DEV "/tpm7") == 0);
    static const char *const bad[] = { "", "tpm", "TPM0", "tpm-1", "../tpm0", "tpm0/x", "tpmrm0", "tpm0 ",
                                       "tpm12345678901234" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        assert(tpm12_device(bad[i], path, sizeof path) == -EINVAL);
    }
    puts("PASS a recorded node is used as it is; a name that is not tpm and digits is refused, never replaced");

    char blob[129];
    memset(blob, 'a', 128);
    blob[128] = '\0';
    char json[512];
    snprintf(json, sizeof json, "{\"type\":\"locachy-tpm12\",\"keyslots\":[\"1\"],\"blob\":\"%s\"}", blob);
    assert(cryptsetup_token_validate(NULL, json) == 0);
    snprintf(json, sizeof json, "{\"type\":\"locachy-tpm12\",\"keyslots\":[\"1\"],\"blob\":\"%s\",\"tpm_device\":\"tpm1\"}", blob);
    assert(cryptsetup_token_validate(NULL, json) == 0);
    snprintf(json, sizeof json, "{\"type\":\"locachy-tpm12\",\"keyslots\":[\"1\"],\"blob\":\"%s\",\"tpm_device\":\"../sda\"}", blob);
    assert(cryptsetup_token_validate(NULL, json) == -EINVAL);
    snprintf(json, sizeof json, "{\"type\":\"locachy-tpm12\",\"keyslots\":[\"1\"],\"blob\":\"%s\",\"tpm_device\":1}", blob);
    assert(cryptsetup_token_validate(NULL, json) == -EINVAL);
    puts("PASS the token validator takes a token with or without tpm_device and refuses a bad one");
    puts("ALL PASSED");
    return 0;
}
