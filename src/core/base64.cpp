/**
 * @file base64.cpp
 * @brief Minimal base64 helpers used for SSH payload transport
 */

#include "myqueue/base64.h"

#include <stdexcept>

namespace myqueue {

namespace {

const char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    "0123456789+/";

int decodeChar(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    if (c == '=') return -2;
    return -1;
}

} // namespace

std::string base64Encode(const std::string& input) {
    std::string output;
    int val = 0;
    int valb = -6;
    for (unsigned char c : input) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            output.push_back(kBase64Alphabet[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) {
        output.push_back(kBase64Alphabet[((val << 8) >> (valb + 8)) & 0x3F]);
    }
    while (output.size() % 4) {
        output.push_back('=');
    }
    return output;
}

std::string base64Decode(const std::string& input) {
    std::string output;
    int val = 0;
    int valb = -8;
    for (unsigned char c : input) {
        int decoded = decodeChar(c);
        if (decoded == -2) {
            break;
        }
        if (decoded < 0) {
            throw std::runtime_error("Invalid base64 input");
        }
        val = (val << 6) + decoded;
        valb += 6;
        if (valb >= 0) {
            output.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return output;
}

} // namespace myqueue
