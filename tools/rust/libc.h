// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors
// Public C ABI consumed by Rust. Bindgen must only see the target SDK.
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <langinfo.h>
#include <limits.h>
#include <link.h>
#include <locale.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <termios.h>
#include <time.h>
#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <tunix/sync.h>
#include <unistd.h>
#include <utime.h>

// Macros referring to C enum values do not survive preprocessor-only
// extraction. Ask Clang to evaluate them against the same target headers.
enum {
    RS_TIOCGWINSZ = TIOCGWINSZ,
    RS_TIOCSWINSZ = TIOCSWINSZ,
    RS_TIOCGPGRP = TIOCGPGRP,
    RS_TIOCSPGRP = TIOCSPGRP,
    RS_TIOCSCTTY = TIOCSCTTY,
    RS_NCCS = NCCS,
    RS_VINTR = VINTR,
    RS_VQUIT = VQUIT,
    RS_VSUSP = VSUSP,
    RS_VSTART = VSTART,
    RS_VSTOP = VSTOP,
    RS_VLNEXT = VLNEXT,
    RS_ISIG = ISIG,
    RS_NOFLSH = NOFLSH,
    RS_TOSTOP = TOSTOP,
    RS_VEOF = VEOF,
    RS_VERASE = VERASE,
    RS_VKILL = VKILL,
    RS_VMIN = VMIN,
    RS_VTIME = VTIME,
    RS_VEOL = VEOL,
    RS_ICRNL = ICRNL,
    RS_IGNBRK = IGNBRK,
    RS_BRKINT = BRKINT,
    RS_IGNPAR = IGNPAR,
    RS_PARMRK = PARMRK,
    RS_INPCK = INPCK,
    RS_ISTRIP = ISTRIP,
    RS_INLCR = INLCR,
    RS_IGNCR = IGNCR,
    RS_IXON = IXON,
    RS_IXANY = IXANY,
    RS_IXOFF = IXOFF,
    RS_OPOST = OPOST,
    RS_ONLCR = ONLCR,
    RS_ICANON = ICANON,
    RS_ECHO = ECHO,
    RS_ECHOE = ECHOE,
    RS_ECHOK = ECHOK,
    RS_ECHONL = ECHONL,
    RS_ECHOCTL = ECHOCTL,
    RS_IEXTEN = IEXTEN,
    RS_CSIZE = CSIZE,
    RS_CS5 = CS5,
    RS_CS6 = CS6,
    RS_CS7 = CS7,
    RS_CS8 = CS8,
    RS_CSTOPB = CSTOPB,
    RS_CREAD = CREAD,
    RS_PARENB = PARENB,
    RS_PARODD = PARODD,
    RS_HUPCL = HUPCL,
    RS_CLOCAL = CLOCAL,
    RS_TCSANOW = TCSANOW,
    RS_TCSADRAIN = TCSADRAIN,
    RS_TCSAFLUSH = TCSAFLUSH,
    RS_TCIFLUSH = TCIFLUSH,
    RS_TCOFLUSH = TCOFLUSH,
    RS_TCIOFLUSH = TCIOFLUSH,
    RS_TIOCGSID = TIOCGSID,
    RS_EPOLL_CLOEXEC = EPOLL_CLOEXEC,
    RS_SS_DISABLE = SS_DISABLE,
    RS_SS_ONSTACK = SS_ONSTACK,
    RS_SIGXCPU = SIGXCPU,
    RS_SIGXFSZ = SIGXFSZ,
    RS_SOMAXCONN = SOMAXCONN,
    RS_MINSIGSTKSZ = MINSIGSTKSZ,
    RS_RLIMIT_CPU = RLIMIT_CPU,
    RS_RLIMIT_STACK = RLIMIT_STACK,
    RS_RLIMIT_FSIZE = RLIMIT_FSIZE,
    RS_RLIMIT_NOFILE = RLIMIT_NOFILE,
    RS_RLIMIT_NPROC = RLIMIT_NPROC,
    RS_RLIMIT_MEMLOCK = RLIMIT_MEMLOCK,
    RS_INADDR_ANY = INADDR_ANY,
    RS_INADDR_LOOPBACK = INADDR_LOOPBACK,
    RS_INADDR_BROADCAST = INADDR_BROADCAST,
};
