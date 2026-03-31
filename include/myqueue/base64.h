/**
 * @file base64.h
 * @brief Minimal base64 helpers used for SSH payload transport
 */

#ifndef MYQUEUE_BASE64_H
#define MYQUEUE_BASE64_H

#include <string>

namespace myqueue {

std::string base64Encode(const std::string& input);
std::string base64Decode(const std::string& input);

} // namespace myqueue

#endif // MYQUEUE_BASE64_H
