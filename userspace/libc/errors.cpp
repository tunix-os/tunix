// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <string.h>
#include <errno.h>

extern "C" char* strerror(int error) {
    const char* message;
    switch (error) {
    case 0:
        message = "Success";
        break;
    case EPERM:
        message = "Operation not permitted";
        break;
    case ENOENT:
        message = "No such file or directory";
        break;
    case ESRCH:
        message = "No such process";
        break;
    case EINTR:
        message = "Interrupted system call";
        break;
    case EIO:
        message = "Input/output error";
        break;
    case EDOM:
        message = "Numerical argument out of domain";
        break;
    case ENXIO:
        message = "No such device or address";
        break;
    case E2BIG:
        message = "Argument list too long";
        break;
    case ENOEXEC:
        message = "Exec format error";
        break;
    case EBADF:
        message = "Bad file descriptor";
        break;
    case ECHILD:
        message = "No child processes";
        break;
    case EAGAIN:
        message = "Resource temporarily unavailable";
        break;
    case ENOMEM:
        message = "Cannot allocate memory";
        break;
    case EACCES:
        message = "Permission denied";
        break;
    case ENOTBLK:
        message = "Block device required";
        break;
    case EFAULT:
        message = "Bad address";
        break;
    case EBUSY:
        message = "Device or resource busy";
        break;
    case EEXIST:
        message = "File exists";
        break;
    case ENODEV:
        message = "No such device";
        break;
    case ENOTDIR:
        message = "Not a directory";
        break;
    case EISDIR:
        message = "Is a directory";
        break;
    case EINVAL:
        message = "Invalid argument";
        break;
    case ENFILE:
        message = "Too many open files in system";
        break;
    case EMFILE:
        message = "Too many open files";
        break;
    case ENOTTY:
        message = "Inappropriate ioctl for device";
        break;
    case ETXTBSY:
        message = "Text file busy";
        break;
    case EMLINK:
        message = "Too many links";
        break;
    case ENOTEMPTY:
        message = "Directory not empty";
        break;
    case EFBIG:
        message = "File too large";
        break;
    case ENOSPC:
        message = "No space left on device";
        break;
    case ESPIPE:
        message = "Illegal seek";
        break;
    case EROFS:
        message = "Read-only file system";
        break;
    case EPIPE:
        message = "Broken pipe";
        break;
    case ERANGE:
        message = "Result out of range";
        break;
    case EDEADLK:
        message = "Resource deadlock avoided";
        break;
    case ENAMETOOLONG:
        message = "File name too long";
        break;
    case ENOLCK:
        message = "No locks available";
        break;
    case ENOSYS:
        message = "Function not implemented";
        break;
    case ENOMSG:
        message = "No message of desired type";
        break;
    case EIDRM:
        message = "Identifier removed";
        break;
    case EOVERFLOW:
        message = "Value too large for data type";
        break;
    case EILSEQ:
        message = "Invalid or incomplete multibyte character";
        break;
    case ENOTSOCK:
        message = "Socket operation on non-socket";
        break;
    case EMSGSIZE:
        message = "Message too long";
        break;
    case ENOPROTOOPT:
        message = "Protocol not available";
        break;
    case EPROTOTYPE:
        message = "Protocol wrong type for socket";
        break;
    case ENETDOWN:
        message = "Network is down";
        break;
    case ENETRESET:
        message = "Network dropped connection on reset";
        break;
    case ECONNABORTED:
        message = "Software caused connection abort";
        break;
    case EPROTONOSUPPORT:
        message = "Protocol not supported";
        break;
    case ENOTSUP:
        message = "Operation not supported";
        break;
    case EAFNOSUPPORT:
        message = "Address family not supported";
        break;
    case ENOBUFS:
        message = "No buffer space available";
        break;
    case EADDRNOTAVAIL:
        message = "Address not available";
        break;
    case ENETUNREACH:
        message = "Network is unreachable";
        break;
    case EPROTO:
        message = "Protocol error";
        break;
    case EHOSTUNREACH:
        message = "Host is unreachable";
        break;
    case ECONNRESET:
        message = "Connection reset by peer";
        break;
    case EISCONN:
        message = "Socket is already connected";
        break;
    case EINPROGRESS:
        message = "Operation in progress";
        break;
    case ENOTCONN:
        message = "Socket is not connected";
        break;
    case EDESTADDRREQ:
        message = "Destination address required";
        break;
    case EADDRINUSE:
        message = "Address already in use";
        break;
    case ETIMEDOUT:
        message = "Connection timed out";
        break;
    case ECONNREFUSED:
        message = "Connection refused";
        break;
    case EALREADY:
        message = "Operation already in progress";
        break;
    case EBADR:
        message = "Invalid request descriptor";
        break;
    case ENODATA:
        message = "No data available";
        break;
    case ESTALE:
        message = "Stale identity or state";
        break;
    case ECANCELED:
        message = "Operation canceled";
        break;
    case EOWNERDEAD:
        message = "Mutex owner died";
        break;
    case ENOTRECOVERABLE:
        message = "Mutex state is not recoverable";
        break;
    default:
        message = "Unknown error";
        break;
    }
    // POSIX's historic signature is mutable; the returned storage is read-only.
    return const_cast<char*>(message);
}

extern "C" char* strerror_l(int error, locale_t) {
    // Both installed locale profiles share the English message table.
    return strerror(error);
}

extern "C" char* strsignal(int signal) {
    const char* message;
    switch (signal) {
    case SIGHUP:
        message = "Hangup";
        break;
    case SIGINT:
        message = "Interrupt";
        break;
    case SIGQUIT:
        message = "Quit";
        break;
    case SIGILL:
        message = "Illegal instruction";
        break;
    case SIGTRAP:
        message = "Trace trap";
        break;
    case SIGABRT:
        message = "Aborted";
        break;
    case SIGBUS:
        message = "Bus error";
        break;
    case SIGFPE:
        message = "Floating-point exception";
        break;
    case SIGKILL:
        message = "Killed";
        break;
    case SIGSEGV:
        message = "Segmentation fault";
        break;
    case SIGPIPE:
        message = "Broken pipe";
        break;
    case SIGALRM:
        message = "Alarm clock";
        break;
    case SIGTERM:
        message = "Terminated";
        break;
    case SIGCHLD:
        message = "Child status changed";
        break;
    case SIGCONT:
        message = "Continued";
        break;
    case SIGSTOP:
        message = "Stopped";
        break;
    case SIGTSTP:
        message = "Terminal stop";
        break;
    case SIGTTIN:
        message = "Background terminal input";
        break;
    case SIGTTOU:
        message = "Background terminal output";
        break;
    case SIGURG:
        message = "Urgent data";
        break;
    case SIGXCPU:
        message = "CPU time limit exceeded";
        break;
    case SIGXFSZ:
        message = "File size limit exceeded";
        break;
    case SIGWINCH:
        message = "Window size changed";
        break;
    default:
        message = "Unknown signal";
        break;
    }
    return const_cast<char*>(message);
}
