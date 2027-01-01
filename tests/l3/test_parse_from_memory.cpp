// Level III products parsed from bytes in memory (what the app's archive
// playback does) must decode exactly like the same file read from disk, on
// every standard library. std::stringstream::pubsetbuf, used for this before,
// is ignored by libc++ and MSVC, which left the parser an empty stream (#160).
#include "sci/l3/FrameEncoder.h"
#include "sci/l3/LevelIII_Parser.h"
#include "../../level3/src/MemoryStream.h"

#include <cassert>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace sci::l3;

static void testMemoryStream() {
    const char bytes[] = "0123456789";
    MemoryIStream is(bytes, 10);
    assert(is.get() == '0');
    assert(is.tellg() == std::streampos(1));
    is.seekg(5, std::ios::beg);
    assert(is.get() == '5');
    is.seekg(-2, std::ios::cur);
    assert(is.get() == '4');
    is.seekg(-1, std::ios::end);
    assert(is.get() == '9');
    assert(is.peek() == std::char_traits<char>::eof());
    // Seeking clears eof; seeking out of range fails without moving.
    is.clear();
    is.seekg(0);
    assert(is.good() && is.get() == '0');
    is.seekg(11, std::ios::beg);
    assert(is.fail());
    is.clear();
    assert(is.tellg() == std::streampos(1));
    char buf[4] = {};
    is.seekg(2);
    assert(is.read(buf, 3) && std::string(buf, 3) == "234");
    const std::string rest(std::istreambuf_iterator<char>(is), {});
    assert(rest == "56789");

    MemoryIStream empty(nullptr, 0);
    assert(empty.peek() == std::char_traits<char>::eof());
}

static std::vector<uint8_t> readFile(const char* path) {
    std::ifstream f(path, std::ios::binary);
    assert(f);
    return {std::istreambuf_iterator<char>(f), {}};
}

static void testProduct(const char* path) {
    const std::vector<uint8_t> raw = readFile(path);
    assert(raw.size() > 2048);

    // The archive reads a 2 KB prefix first and peeks at its headers.
    ProductHeader header;
    assert(PeekLevel3Product(std::vector<uint8_t>(raw.begin(), raw.begin() + 2048), header));
    assert(header.product_code > 0);
    assert(!header.category.empty());
    assert(!header.filename.empty());

    Parser fromFile;
    assert(fromFile.LoadFile(path));
    Parser fromMemory;
    assert(fromMemory.LoadData(raw));
    assert(fromMemory.product_description_block().product_code == header.product_code);
    assert(fromFile.product_description_block().product_code == header.product_code);

    if (!header.feature) {
        const RadarFrame a = fromFile.ExtractRadarFrame();
        const RadarFrame b = fromMemory.ExtractRadarFrame();
        assert(a.ray_count > 0 && a.gate_count > 0);
        assert(a.ray_count == b.ray_count && a.gate_count == b.gate_count);
        assert(a.data == b.data);
    }

    std::cout << path << ": product " << header.product_code << " (" << header.category << ") -> "
              << header.filename << std::endl;
}

int main(int argc, char** argv) {
    testMemoryStream();
    if (argc < 2) {
        std::cerr << "usage: test_parse_from_memory <Level III file>..." << std::endl;
        return 2;
    }
    for (int i = 1; i < argc; ++i) testProduct(argv[i]);
    return 0;
}
