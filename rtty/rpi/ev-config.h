/* libev settings for Debian/glibc builds (rtty/rpi/build-deb.sh), instead of running configure.
 * As ../ev-config.h, but with clock_gettime() from the C library instead of the raw
 * clock_gettime syscall: on 32-bit ARM, Debian 13 builds with a 64-bit time_t, and the
 * raw (32-bit) syscall then fills the timespec wrongly, so every libev timer fires at
 * once (rtty "register timeout" right after connecting). */
#define HAVE_SYS_EPOLL_H 1
#define HAVE_EPOLL_CTL 1
#define HAVE_POLL_H 1
#define HAVE_POLL 1
#define HAVE_SYS_SELECT_H 1
#define HAVE_SELECT 1
#define HAVE_SYS_EVENTFD_H 1
#define HAVE_EVENTFD 1
#define HAVE_SYS_SIGNALFD_H 1
#define HAVE_SIGNALFD 1
#define HAVE_CLOCK_SYSCALL 0
#define HAVE_CLOCK_GETTIME 1
#define HAVE_NANOSLEEP 1
#define HAVE_FLOOR 1
#define HAVE_SYS_INOTIFY_H 1
#define HAVE_INOTIFY_INIT 1
#define HAVE_KERNEL_RWF_T 0
#define HAVE_LINUX_AIO_ABI_H 0
#define HAVE_LINUX_FS_H 0
#define EV_USE_IOURING 0
#define EV_USE_LINUXAIO 0
