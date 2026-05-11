#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

#define PAGE_SIZE 4096

static void hexdump(const char *p, int n)
{
    int i;
    for (i = 0; i < n && i < 64; i++)
        printf("%02x ", (unsigned char)p[i]);
    printf("\n");
}

int main(int argc, char **argv)
{
    const char *dev = argc > 1 ? argv[1] : "/dev/chardrv_lab4_0";
    int chunk_idx = argc > 2 ? atoi(argv[2]) : 0;
    off_t offset = (off_t)chunk_idx * PAGE_SIZE;

    int fd = open(dev, O_RDWR);
    if (fd < 0) { perror("open"); return 1; }

    char *p = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, offset);
    if (p == MAP_FAILED) { perror("mmap"); close(fd); return 1; }

    printf("=== mmap %s chunk[%d] (offset=%ld) ===\n", dev, chunk_idx, offset);
    printf("First 64 bytes (hex):\n");
    hexdump(p, 64);
    printf("As string: \"%.64s\"\n", p);

    if (argc > 3) {
        const char *new_data = argv[3];
        size_t len = strlen(new_data);
        if (len > PAGE_SIZE) len = PAGE_SIZE;
        memcpy(p, new_data, len);
        printf("\nModified first %zu bytes\n", len);
    }

    munmap(p, PAGE_SIZE);
    close(fd);
    return 0;
}
