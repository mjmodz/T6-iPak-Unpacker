#pragma once

#include <cstddef>
#include <cstdint>

namespace image_names {

bool load(const char* directory, char* error_buffer, std::size_t error_buffer_size);
bool find(std::uint32_t hash, char* output_buffer, std::size_t output_buffer_size);
std::size_t count();
void clear();

}
