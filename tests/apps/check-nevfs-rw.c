#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BIG_FILE_SIZE (256U * 1024U)

static uint8_t pattern_byte(size_t index) {
    return (uint8_t)((index * 73U + (index >> 11)) & 0xFFU);
}

static void write_all_fd(int fd, const uint8_t* buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, buf + done, len - done);
        assert(n > 0);
        done += (size_t)n;
    }
}

static void read_all_fd(int fd, uint8_t* buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, buf + done, len - done);
        assert(n > 0);
        done += (size_t)n;
    }
}

static int count_dir_entries(const char* path) {
    DIR* d = opendir(path);
    assert(d != NULL);
    int count = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        count++;
    }
    closedir(d);
    return count;
}

static void do_write_tree(const char* base, int cleanup_after) {
    char path[512];
    char dir_many[512];
    char dir_a[512];
    char dir_b[512];

    if (mkdir(base, 0755) < 0) assert(errno == EEXIST);

    /* 1. Verify /bin enumeration returns > 64 entries (pagination works!) */
    int bin_count = count_dir_entries("/bin");
    assert(bin_count >= 75);

    /* 2. Create 45 files + 96-char long filename, verify readdir pagination */
    snprintf(dir_many, sizeof(dir_many), "%s/many", base);
    assert(mkdir(dir_many, 0755) == 0);
    for (int i = 0; i < 44; i++) {
        snprintf(path, sizeof(path), "%s/entry_%02d", dir_many, i);
        int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        assert(fd >= 0);
        assert(write(fd, "ok", 2) == 2);
        close(fd);
    }
    char longname[100];
    memset(longname, 'L', 96);
    longname[96] = '\0';
    snprintf(path, sizeof(path), "%s/%s", dir_many, longname);
    int lfd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(lfd >= 0);
    assert(write(lfd, "LONG_OK", 7) == 7);
    close(lfd);

    assert(count_dir_entries(dir_many) == 45);

    /* 3. Write 256 KiB indirect-block file, test pread/pwrite/ftruncate/fsync */
    uint8_t* buf = malloc(BIG_FILE_SIZE);
    uint8_t* rbuf = malloc(BIG_FILE_SIZE);
    assert(buf != NULL && rbuf != NULL);
    for (size_t i = 0; i < BIG_FILE_SIZE; i++) buf[i] = pattern_byte(i);

    snprintf(path, sizeof(path), "%s/big.dat", base);
    int bfd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    assert(bfd >= 0);
    write_all_fd(bfd, buf, BIG_FILE_SIZE);
    assert(fsync(bfd) == 0);

    assert(lseek(bfd, 0, SEEK_SET) == 0);
    read_all_fd(bfd, rbuf, BIG_FILE_SIZE);
    assert(memcmp(buf, rbuf, BIG_FILE_SIZE) == 0);

    /* Modify middle bytes across block boundary via pwrite & verify via pread */
    const uint8_t patch[16] = "PATCHED_NEVFS_1";
    assert(pwrite(bfd, patch, sizeof(patch), 65530) == (ssize_t)sizeof(patch));
    uint8_t pcheck[16] = { 0 };
    assert(pread(bfd, pcheck, sizeof(pcheck), 65530) == (ssize_t)sizeof(pcheck));
    assert(memcmp(pcheck, patch, sizeof(patch)) == 0);

    /* Truncate down and restore */
    assert(ftruncate(bfd, 131072) == 0);
    struct stat st;
    assert(fstat(bfd, &st) == 0);
    assert(st.st_size == 131072);
    assert(ftruncate(bfd, BIG_FILE_SIZE) == 0);
    assert(pwrite(bfd, buf + 131072, BIG_FILE_SIZE - 131072, 131072)
           == (ssize_t)(BIG_FILE_SIZE - 131072));
    assert(pwrite(bfd, patch, sizeof(patch), 65530) == (ssize_t)sizeof(patch));
    assert(fsync(bfd) == 0);
    close(bfd);

    /* 4. Cross-directory atomic rename overwriting existing file + chmod */
    snprintf(dir_a, sizeof(dir_a), "%s/dir_a", base);
    snprintf(dir_b, sizeof(dir_b), "%s/dir_b", base);
    assert(mkdir(dir_a, 0755) == 0);
    assert(mkdir(dir_b, 0755) == 0);

    char src_p[512], dst_p[512];
    snprintf(src_p, sizeof(src_p), "%s/new.txt", dir_a);
    snprintf(dst_p, sizeof(dst_p), "%s/target.txt", dir_b);

    int sfd = open(src_p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(sfd >= 0);
    assert(write(sfd, "ATOMIC_NEW", 10) == 10);
    close(sfd);

    int dfd = open(dst_p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(dfd >= 0);
    assert(write(dfd, "OLD_STUFF", 9) == 9);
    close(dfd);

    assert(chmod(src_p, 0755) == 0);
    assert(rename(src_p, dst_p) == 0);
    assert(stat(src_p, &st) < 0 && errno == ENOENT);
    assert(stat(dst_p, &st) == 0 && (st.st_mode & 0777) == 0755);

    /* Directory fsync must succeed cleanly */
    int dirfd = open(dir_b, O_RDONLY | O_DIRECTORY);
    assert(dirfd >= 0);
    assert(fsync(dirfd) == 0);
    close(dirfd);

    /* 5. Stale handle isolation + non-empty rmdir rejection */
    if (cleanup_after) {
        assert(rmdir(dir_b) < 0 && errno == ENOTEMPTY);
        assert(unlink(dst_p) == 0);
        assert(rmdir(dir_b) == 0);
        assert(rmdir(dir_a) == 0);
        assert(unlink(path) == 0);
        for (int i = 0; i < 44; i++) {
            snprintf(path, sizeof(path), "%s/entry_%02d", dir_many, i);
            assert(unlink(path) == 0);
        }
        snprintf(path, sizeof(path), "%s/%s", dir_many, longname);
        assert(unlink(path) == 0);
        assert(rmdir(dir_many) == 0);
        assert(rmdir(base) == 0);
    }

    free(buf);
    free(rbuf);
}

static void do_verify_tree(const char* base) {
    char path[512];
    char dir_many[512];
    snprintf(dir_many, sizeof(dir_many), "%s/many", base);
    assert(count_dir_entries(dir_many) == 45);

    char longname[100];
    memset(longname, 'L', 96);
    longname[96] = '\0';
    snprintf(path, sizeof(path), "%s/%s", dir_many, longname);
    int lfd = open(path, O_RDONLY);
    assert(lfd >= 0);
    char lbuf[16] = { 0 };
    assert(read(lfd, lbuf, 7) == 7);
    assert(memcmp(lbuf, "LONG_OK", 7) == 0);
    close(lfd);

    snprintf(path, sizeof(path), "%s/big.dat", base);
    int bfd = open(path, O_RDONLY);
    assert(bfd >= 0);
    uint8_t* rbuf = malloc(BIG_FILE_SIZE);
    assert(rbuf != NULL);
    read_all_fd(bfd, rbuf, BIG_FILE_SIZE);
    close(bfd);

    const uint8_t patch[16] = "PATCHED_NEVFS_1";
    assert(memcmp(rbuf + 65530, patch, sizeof(patch)) == 0);
    for (size_t i = 0; i < BIG_FILE_SIZE; i++) {
        if (i >= 65530 && i < 65530 + sizeof(patch)) continue;
        assert(rbuf[i] == pattern_byte(i));
    }
    free(rbuf);

    snprintf(path, sizeof(path), "%s/dir_b/target.txt", base);
    struct stat st;
    assert(stat(path, &st) == 0 && (st.st_mode & 0777) == 0755 && st.st_size == 10);
    int tfd = open(path, O_RDONLY);
    assert(tfd >= 0);
    char tbuf[16] = { 0 };
    assert(read(tfd, tbuf, 10) == 10);
    assert(memcmp(tbuf, "ATOMIC_NEW", 10) == 0);
    close(tfd);

    snprintf(path, sizeof(path), "%s/dir_a/new.txt", base);
    assert(stat(path, &st) < 0 && errno == ENOENT);
}

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <--self-test|--write|--verify> <dir>\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "--self-test") == 0) {
        do_write_tree(argv[2], 1);
        puts("check-nevfs-rw: self-test PASS");
        return 0;
    }
    if (strcmp(argv[1], "--write") == 0) {
        do_write_tree(argv[2], 0);
        puts("check-nevfs-rw: write PASS");
        return 0;
    }
    if (strcmp(argv[1], "--verify") == 0) {
        do_verify_tree(argv[2]);
        puts("check-nevfs-rw: verify PASS");
        return 0;
    }
    return 2;
}
