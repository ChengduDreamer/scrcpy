#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <functional>
#include <string>
#include <string_view>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace tc {

// One owner, one same-directory temporary file. Neither failed verification
// nor teardown may unlink the destination, even when overwrite was requested.
class StagedUpload {
public:
    using Tracker = void (*)(const std::string&, uint64_t, uint64_t, bool) noexcept;
    StagedUpload() = default;
    StagedUpload(const StagedUpload&) = delete;
    StagedUpload& operator=(const StagedUpload&) = delete;
    ~StagedUpload() {
        if (!temporary_.empty() && ownsTemporary()) ::unlink(temporary_.c_str());
        if (fd_ >= 0) ::close(fd_);
        forget();
    }

    bool open(const std::string& directory, Tracker tracker = nullptr) {
        if (fd_ >= 0 || !temporary_.empty()) return false;
        std::string path = directory + "/.originpixel-XXXXXX";
        fd_ = ::mkstemp(path.data());
        if (fd_ < 0) return false;
        struct stat info{};
        if (::fstat(fd_, &info) != 0) {
            ::unlink(path.c_str());
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        device_ = info.st_dev;
        inode_ = info.st_ino;
        temporary_.swap(path);
        tracker_ = tracker;
        if (tracker_) tracker_(temporary_, device_, inode_, true);
        return true;
    }

    bool append(std::string_view bytes, bool nearEnd = false) {
        while (!bytes.empty()) {
            const auto n = ::write(fd_, bytes.data(), bytes.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            bytes.remove_prefix(static_cast<size_t>(n));
            written_ += static_cast<uint64_t>(n);
        }
        // Large transfers otherwise leave an entire burst of dirty pages for
        // the filesystem to drain during a later packet or the final rename.
        // When at most one packet remains, commit will flush the whole
        // tail. Avoid two consecutive fsyncs at the 32 MiB boundary.
        if (!nearEnd && written_ - flushed_ >= 32ULL * 1024 * 1024 && !syncData()) return false;
        return true;
    }

    uint64_t written() const { return written_; }

    bool commit(const std::string& target, uint64_t expected, bool replaceExisting = true,
                const std::function<bool()>& canPublish = {}) {
        struct stat info{};
        if (fd_ < 0 || written_ != expected || !syncData()
            || ::fstat(fd_, &info) != 0 || info.st_size < 0
            || static_cast<uint64_t>(info.st_size) != expected) return false;
        const int fd = fd_;
        fd_ = -1;
        if (::close(fd) != 0 || !ownsTemporary()) return false;
        // A disconnect or cancel may arrive while storage is blocked in fsync/close.
        if (canPublish && !canPublish()) return false;
        if (replaceExisting) {
            if (::rename(temporary_.c_str(), target.c_str()) != 0) return false;
        } else if (!publishNew(target.c_str(), canPublish)) {
            return false;
        }
        forget();
        return true;
    }

private:
    bool syncData() {
        while (::fsync(fd_) != 0) {
            if (errno != EINTR) return false;
        }
        flushed_ = written_;
        return true;
    }

    bool ownsTemporary() const {
        struct stat current{};
        return ::lstat(temporary_.c_str(), &current) == 0 && S_ISREG(current.st_mode)
            && current.st_dev == device_ && current.st_ino == inode_;
    }

    void forget() {
        if (tracker_ && !temporary_.empty()) tracker_(temporary_, device_, inode_, false);
        temporary_.clear();
    }

    bool publishNew(const char *target, const std::function<bool()>& canPublish) {
#ifdef SYS_renameat2
        constexpr unsigned noReplace = 1; // RENAME_NOREPLACE
        if (::syscall(SYS_renameat2, AT_FDCWD, temporary_.c_str(), AT_FDCWD, target, noReplace) == 0)
            return true;
        if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOSYS) return false;
#endif
        // Some emulated storage (FUSE) rejects RENAME_NOREPLACE. Reserve
        // only after the complete file is durable. Never take an existing
        // name, and only clean up an unchanged reservation that we own.
        const int reservation = ::open(target, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (reservation < 0) return false;
        auto isOurs = [reservation, target] {
            struct stat created{}, current{};
            return ::fstat(reservation, &created) == 0 && ::lstat(target, &current) == 0
                && created.st_dev == current.st_dev && created.st_ino == current.st_ino
                && S_ISREG(current.st_mode) && current.st_size == 0;
        };
        const bool ok = isOurs() && (!canPublish || canPublish()) && ::rename(temporary_.c_str(), target) == 0;
        if (!ok && isOurs()) ::unlink(target);
        ::close(reservation);
        return ok;
    }

    int fd_ = -1;
    dev_t device_{};
    ino_t inode_{};
    Tracker tracker_ = nullptr;
    uint64_t written_ = 0;
    uint64_t flushed_ = 0;
    std::string temporary_;
};

} // namespace tc
