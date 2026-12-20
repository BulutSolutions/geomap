#pragma once
#include "network_store.h"
#include <stddef.h>
#include <string.h>

namespace service {
constexpr size_t capacity = 192;
struct Config {
    networks::List networks;
    char address[capacity];
};
inline bool valid_address(const char* value) {
    if (!value || strncmp(value, "https://", 8)) return false;
    size_t n = strnlen(value, capacity);
    if (n >= capacity || n < 12 || value[n-1] != '/') return false;
    size_t label = 0;
    bool dot = false;
    for (size_t i = 8; i < n-1; ++i) {
        const unsigned char c = value[i];
        if (c == '.') {
            if (!label || value[i-1] == '-') return false;
            dot = true;
            label = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || (label && c == '-'))) return false;
        if (++label > 63) return false;
    }
    return dot && label && value[n-2] != '-';
}
inline bool read_seed(const char* block, size_t len, char (&address)[capacity]) {
    if (!block || len < 4+capacity || memcmp(block,"GM01",4) ||
        !valid_address(block+4)) return false;
    strcpy(address,block+4);
    return true;
}
inline bool valid(const Config& cfg) {
    return networks::valid(cfg.networks) &&
           (!cfg.address[0] || valid_address(cfg.address));
}
}
