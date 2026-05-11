SUMMARY = "Lab4: hrtimer + tasklet + GPIO for chardrv lifecycle"
DESCRIPTION = "${SUMMARY}"
LICENSE = "CLOSED"

inherit module

SRC_URI = "file://Makefile \
           file://chardrv_lab4.c \
           file://mmap_test.c"

do_compile:append() {
  ${CC} ${CFLAGS} ${LDFLAGS} mmap_test.c -o mmap_test
}


S = "${WORKDIR}"
RPROVIDES:${PN} += "kernel-module-chardrv-lab4"
