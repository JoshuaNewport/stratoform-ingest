#pragma once

#include <cstddef>
#include <ios>
#include <istream>
#include <streambuf>

namespace sci::l3 {

// Read-only, seekable stream over bytes the caller keeps alive, without a
// copy. std::stringstream::rdbuf()->pubsetbuf() was used for this before, but
// what setbuf does on a stringbuf is implementation-defined: libstdc++ reads
// the given buffer, while libc++ (macOS, Android) and MSVC ignore it and the
// stream stays empty (stratoform-ingest#160).
class MemoryStreamBuf : public std::streambuf {
public:
    MemoryStreamBuf(const void* data, std::size_t size) {
        char* begin = static_cast<char*>(const_cast<void*>(data));
        setg(begin, begin, begin + size);
    }

protected:
    pos_type seekoff(off_type off, std::ios_base::seekdir dir, std::ios_base::openmode which) override {
        if (!(which & std::ios_base::in)) return pos_type(off_type(-1));
        const off_type size = egptr() - eback();
        off_type base = 0;
        if (dir == std::ios_base::cur) base = gptr() - eback();
        else if (dir == std::ios_base::end) base = size;
        const off_type target = base + off;
        if (target < 0 || target > size) return pos_type(off_type(-1));
        setg(eback(), eback() + target, egptr());
        return pos_type(target);
    }

    pos_type seekpos(pos_type pos, std::ios_base::openmode which) override {
        return seekoff(off_type(pos), std::ios_base::beg, which);
    }
};

class MemoryIStream : private MemoryStreamBuf, public std::istream {
public:
    MemoryIStream(const void* data, std::size_t size)
        : MemoryStreamBuf(data, size), std::istream(static_cast<std::streambuf*>(this)) {}
};

} // namespace sci::l3
