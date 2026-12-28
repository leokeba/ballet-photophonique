#pragma once

// The recorder's files (docs/DESIGN.md section 5.6): recordings/<name>.mid
// in TesserKIT's Files (LittleFS), through its helpers, which write whole
// files atomically.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "TesserKIT.h"
#include "photophonique/recorder.h"

class ClipFilesOnFiles : public photophonique::ClipFiles {
public:
    explicit ClipFilesOnFiles(tesserkit::Files& files) : files_(files) {}

    std::vector<photophonique::ClipEntry> list() override {
        std::vector<photophonique::ClipEntry> out;
        if (!files_.mounted()) return out;
        for (const tesserkit::FileEntry& e : files_.list(kDir)) {
            size_t n = e.name.size();
            if (e.isDir || n <= 4 || e.name[0] == '.' || e.name.compare(n - 4, 4, ".mid") != 0) continue;
            out.push_back({e.name.substr(0, n - 4), e.size});
        }
        return out;
    }
    bool read(const std::string& name, std::string& out) override {
        return files_.read(path(name), out, photophonique::kMaxFile).isOk();
    }
    bool write(const std::string& name, std::string_view data) override {
        return files_.write(path(name), data).isOk();
    }
    bool remove(const std::string& name) override { return files_.remove(path(name)).isOk(); }
    bool rename(const std::string& from, const std::string& to) override {
        return files_.rename(path(from), path(to)).isOk();
    }
    std::unique_ptr<photophonique::smf::Bytes> open(const std::string& name) override {
        return File::open(files_.path(path(name)));
    }
    std::unique_ptr<photophonique::ClipUpload> upload(const std::string& name, uint64_t size,
                                                      tesser::Check& why) override {
        if (!files_.mounted()) {
            why = tesser::Check::fail(tesser::Status::NotAllowed, "no filesystem");
            return nullptr;
        }
        // The one of that name is there until this one is whole and checked.
        if (size > files_.roomBytes()) {
            why = tesser::Check::fail(tesser::Status::TooLarge, "not enough space: delete recordings first");
            return nullptr;
        }
        files_.mkdir(kDir);
        std::string target = files_.path(path(name));
        std::string temp = files_.path(kDir) + "/." + name + ".part";
        FILE* f = target.empty() ? nullptr : fopen(temp.c_str(), "wb");
        if (!f) {
            why = tesser::Check::fail(tesser::Status::Internal, "the file couldn't be written");
            return nullptr;
        }
        return std::unique_ptr<photophonique::ClipUpload>(
            new Upload(files_, path(name), std::move(target), std::move(temp), f));
    }

private:
    // Read through no buffer of its own: who reads it has one.
    class File : public photophonique::smf::Bytes {
    public:
        static std::unique_ptr<photophonique::smf::Bytes> open(const std::string& path) {
            struct stat st;
            if (path.empty() || stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return nullptr;
            int fd = ::open(path.c_str(), O_RDONLY);
            if (fd < 0) return nullptr;
            return std::unique_ptr<photophonique::smf::Bytes>(new File(fd, static_cast<uint32_t>(st.st_size)));
        }
        ~File() override { ::close(fd_); }
        uint32_t size() const override { return size_; }
        size_t read(uint32_t at, uint8_t* buf, size_t n) override {
            if (at != at_ && lseek(fd_, static_cast<off_t>(at), SEEK_SET) < 0) return 0;
            ssize_t got = ::read(fd_, buf, n);
            at_ = got > 0 ? at + static_cast<uint32_t>(got) : UINT32_MAX;
            return got > 0 ? static_cast<size_t>(got) : 0;
        }

    private:
        File(int fd, uint32_t size) : fd_(fd), size_(size) {}
        int fd_;
        uint32_t size_;
        uint32_t at_ = 0;
    };

    // As Files' own uploads: a hidden file beside it, renamed over it.
    class Upload : public photophonique::ClipUpload {
    public:
        Upload(tesserkit::Files& files, std::string rel, std::string target, std::string temp, FILE* f)
            : files_(files), rel_(std::move(rel)), target_(std::move(target)), temp_(std::move(temp)), f_(f) {}
        ~Upload() override {
            if (f_) fclose(f_);
            if (!kept_) ::remove(temp_.c_str());
        }
        tesser::Check write(const uint8_t* data, size_t len) override {
            return fwrite(data, 1, len, f_) == len ? tesser::Check::ok() : tesserkit::fileWriteError(errno);
        }
        std::unique_ptr<photophonique::smf::Bytes> finish() override {
            bool whole = fclose(f_) == 0;
            f_ = nullptr;
            return whole ? File::open(temp_) : nullptr;
        }
        bool keep() override {
            kept_ = ::rename(temp_.c_str(), target_.c_str()) == 0;
            if (kept_) files_.touched(rel_);
            return kept_;
        }

    private:
        tesserkit::Files& files_;
        std::string rel_, target_, temp_;
        FILE* f_;
        bool kept_ = false;
    };

    static constexpr const char* kDir = "recordings";
    static std::string path(const std::string& name) { return std::string(kDir) + "/" + name + ".mid"; }

    tesserkit::Files& files_;
};
