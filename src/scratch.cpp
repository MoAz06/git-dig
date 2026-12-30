#include "scratch.h"

#include "system.h"
#include "util.h"

ScratchFile::~ScratchFile() {
    if (fd_ >= 0) close_scratch_file(fd_);
}

ScratchFile::Piece ScratchFile::put(const void* data, uint64_t size) {
    std::unique_lock lock(mutex_);
    if (fd_ < 0) fd_ = open_scratch_file(path_);
    if (fd_ < 0) die("cannot write " + path_);
    Piece piece{end_, size};
    end_ += size;
    lock.unlock();  // everyone writes in a place of their own

    if (!write_at(fd_, data, size, piece.offset)) die("cannot write " + path_ + ", is the disk full?");
    return piece;
}

void ScratchFile::get(Piece piece, void* data) const {
    if (!read_at(fd_, data, piece.size, piece.offset)) die("cannot read " + path_);
}
