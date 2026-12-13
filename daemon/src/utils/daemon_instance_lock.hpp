#pragma once
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace openstation {
// POSIX record locks belong to the process: forked helpers cannot keep this
// lock alive after the daemon exits. Never unlink the file (inode is the lock).
class DaemonInstanceLock {
public:
    DaemonInstanceLock() = default;
    DaemonInstanceLock(const DaemonInstanceLock&) = delete;
    DaemonInstanceLock& operator=(const DaemonInstanceLock&) = delete;
    ~DaemonInstanceLock() { if (fd_ >= 0) ::close(fd_); }
    bool acquire(const char* path) {
        if (fd_ >= 0) { errno = EALREADY; return false; }
        int fd = ::open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        struct flock lock {};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        if (::fcntl(fd, F_SETLK, &lock) < 0) {
            const int error = errno;
            ::close(fd);
            errno = error;
            return false;
        }
        fd_ = fd;
        return true;
    }
private:
    int fd_ = -1;
};
}
