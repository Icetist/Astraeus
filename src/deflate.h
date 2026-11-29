#pragma once
// The writing half of deflate, for the shelf's zips; sys_inflate.cpp reads it back.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sys::deflate {

uint32_t Crc(uint32_t crc, const void* data, size_t n); // zip's crc-32, 0 to start

class Encoder { // raw deflate, fed in pieces of any size; each piece's whole output lands in out
public:
    void Put(const uint8_t* data, size_t n, bool last, std::string& out);

private:
    void Block(size_t at, size_t n, bool final, std::string& out); // buf[at, at+n) with whatever before it as the window
    void Bits(uint32_t v, int n, std::string& out);
    void Align(std::string& out);
    std::vector<uint8_t> buf; // the window, then what hasn't been compressed yet
    size_t pend = 0; // where in buf that starts
    std::vector<uint32_t> syms; // one block's literals and matches
    std::vector<int32_t> head, prev;
    uint64_t acc = 0;
    int held = 0; // bits in acc
};

}
