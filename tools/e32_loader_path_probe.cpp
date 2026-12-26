// 定位 Bionic ARM 静态程序在 qemu-user/DrvFS 上的 realpath 身份检查差异。
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

__asm__(".pushsection .tbss,\"awT\",%nobits\n.balign 32\n.space 32\n.popsection\n");

template <class Stat>
void report_stat(const char *name, int result, int error, const Stat &value) {
    printf("%s result=%d errno=%d dev=%" PRIu64 " ino=%" PRIu64 " mode=%o size=%" PRId64 "\n",
           name, result, error, static_cast<uint64_t>(value.st_dev),
           static_cast<uint64_t>(value.st_ino), static_cast<unsigned>(value.st_mode),
           static_cast<int64_t>(value.st_size));
    printf("%s raw=", name);
    const auto *bytes = reinterpret_cast<const unsigned char *>(&value);
    for (size_t i = 0; i < sizeof(value); ++i) printf("%02x", bytes[i]);
    putchar('\n');
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char *path = argv[1];
    printf("path=%s\nstat-size=%zu stat64-size=%zu stat-dev=%zu stat-ino=%zu stat64-dev=%zu stat64-ino=%zu\n",
           path, sizeof(struct stat), sizeof(struct stat64), offsetof(struct stat, st_dev),
           offsetof(struct stat, st_ino), offsetof(struct stat64, st_dev), offsetof(struct stat64, st_ino));
    printf("dev_t-size=%zu ino_t-size=%zu\n", sizeof(dev_t), sizeof(ino_t));
    struct stat ordinary = {};
    struct stat64 wide = {};
    errno = 0;
    int result = stat(path, &ordinary);
    report_stat("stat", result, errno, ordinary);
    errno = 0;
    result = stat64(path, &wide);
    report_stat("stat64", result, errno, wide);
    int fd = open(path, O_PATH | O_CLOEXEC);
    printf("open-fd=%d errno=%d\n", fd, errno);
    if (fd < 0) return 1;
    memset(&ordinary, 0, sizeof(ordinary));
    errno = 0;
    result = fstat(fd, &ordinary);
    report_stat("fstat", result, errno, ordinary);
    memset(&wide, 0, sizeof(wide));
    errno = 0;
    result = fstat64(fd, &wide);
    report_stat("fstat64", result, errno, wide);
    ino_t saved_inode = wide.st_ino;
    printf("bionic-realpath-inode-cache=%" PRIu64 " original=%" PRIu64 " identical=%d\n",
           static_cast<uint64_t>(saved_inode), static_cast<uint64_t>(wide.st_ino),
           saved_inode == wide.st_ino);
    memset(&wide, 0, sizeof(wide));
    errno = 0;
    result = fstatat64(AT_FDCWD, path, &wide, 0);
    report_stat("fstatat64", result, errno, wide);
    char proc_path[64];
    snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", fd);
    char target[4096] = {};
    errno = 0;
    ssize_t obtained = readlink(proc_path, target, sizeof(target) - 1);
    printf("readlink result=%zd errno=%d target=%s identical=%d\n", obtained, errno, target, strcmp(target, path) == 0);
    close(fd);
    errno = 0;
    char *canonical = realpath(path, nullptr);
    int canonical_error = errno;
    printf("realpath-allocated result=%s errno=%d error=%s\n", canonical ? canonical : "NULL",
           canonical_error, strerror(canonical_error));
    bool success = canonical != nullptr;
    free(canonical);
    char buffer[4096] = {};
    errno = 0;
    canonical = realpath(path, buffer);
    canonical_error = errno;
    printf("realpath-buffer result=%s errno=%d error=%s\n", canonical ? canonical : "NULL",
           canonical_error, strerror(canonical_error));
    return success ? 0 : 1;
}
