// What an x86 program hands to a device. wow64.dll passes it on as it is, its pointers and handles of 4 bytes; Widened has it
// as a program of 64 bits would have sent it.
#pragma once
#include <vector>

#include "../vm.hpp"

namespace pn {

class Widened {
  public:
    // 'P': a pointer, a handle or a SIZE_T; '4': a number. Points `in` to the copy, with what follows the fields. False if
    // there is less than these.
    bool fields(const char* kinds, u64& in, u32& in_len) {
        const u32 size = static_cast<u32>(4 * std::char_traits<char>::length(kinds));
        if (in_len < size) return false;
        const u8* from = gp<u8>(in);
        const u8* end = from + in_len;
        for (const char* k = kinds; *k; ++k, from += 4) {
            if (*k == 'P') data_.resize(align_up(data_.size(), 8));
            data_.insert(data_.end(), from, from + 4);
            if (*k == 'P') data_.resize(data_.size() + 4);
        }
        data_.resize(align_up(data_.size(), 8));
        data_.insert(data_.end(), from, end);
        in = reinterpret_cast<u64>(data_.data());
        in_len = static_cast<u32>(data_.size());
        return true;
    }

  private:
    std::vector<u8> data_;
};

}  // namespace pn
