#pragma once
#include <stdint.h>
#include <ctype.h>
#include <string.h>

// One versioned NVS blob, newest network first. No pointers or padding.
namespace networks {
constexpr unsigned limit = 5;
struct Entry { char ssid[33]; char password[65]; };
struct List { uint8_t version; uint8_t count; Entry entries[limit]; };
static_assert(sizeof(List) == 492, "Unexpected network record layout");

inline bool valid_entry(const char* ssid, const char* password) {
    if (!ssid || !password || !ssid[0] || strnlen(ssid,33) > 32) return false;
    const size_t n = strnlen(password,65);
    if (n == 64) {
        for (size_t i = 0; i < n; ++i)
            if (!isxdigit(static_cast<unsigned char>(password[i]))) return false;
        return true;
    }
    return n == 0 || (n >= 8 && n <= 63);
}
inline bool valid(const List& list) {
    if (list.version != 1 || list.count > limit) return false;
    for (unsigned i = 0; i < list.count; ++i)
        if (!valid_entry(list.entries[i].ssid, list.entries[i].password)) return false;
    return true;
}
inline bool edit(List& list, const char* ssid, const char* password, bool remove) {
    if (!valid(list) || !valid_entry(ssid, password)) return false;
    unsigned index = 0;
    while (index < list.count && strcmp(ssid, list.entries[index].ssid)) ++index;
    if (index < list.count) {
        --list.count;
        memmove(list.entries+index, list.entries+index+1, (list.count-index)*sizeof(Entry));
        list.entries[list.count] = {};
    } else if (remove || list.count == limit) return false;
    if (!remove) {
        memmove(list.entries+1, list.entries, list.count*sizeof(Entry));
        list.entries[0] = {};
        strcpy(list.entries[0].ssid, ssid);
        strcpy(list.entries[0].password, password);
        ++list.count;
    }
    return true;
}
}
