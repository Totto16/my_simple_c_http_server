

#pragma once

#include "./utils.h"

#include <tstr.h>

NODISCARD tstr get_serve_folder(const tstr* folder_to_resolve);

NODISCARD bool file_is_absolute(const char* file);

NODISCARD GenericData read_entire_file(const char* file_path, OUT_PARAM(size_t) out_len);

NODISCARD bool get_file_size_of_file(const char* file_path, OUT_PARAM(size_t) out_len);

#ifdef __APPLE__
	#define STAT_SIZE_FMT "%lld"
#else
	#define STAT_SIZE_FMT "%ld"
#endif
