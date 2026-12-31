

#include "./utf8_helper.h"

#include <utf8proc.h>

// TODO: prefix all helper variants with tjson in the tjson variants and use the normal name
// here, tjson is a library and it shouldn't pollute the "global namespace"

NODISCARD SimpleHttpUtf8DataResult get_utf8_string(const GenericDataConst data, const size_t size) {

	utf8proc_int32_t* buffer = malloc(sizeof(utf8proc_int32_t) * size);

	if(!buffer) {
		return new_simple_http_utf8_data_result_error(TSTR_STATIC_LIT("failed malloc"));
	}

	utf8proc_ssize_t result = utf8proc_decompose(
	    data, (long)size, buffer, (long)size,
	    (utf8proc_option_t)0); // NOLINT(cppcoreguidelines-narrowing-conversions,clang-analyzer-optin.core.EnumCastOutOfRange)

	if(result < 0) {
		free(buffer);
		return new_simple_http_utf8_data_result_error(
		    tstr_static_from_static_cstr(utf8proc_errmsg(result)));
	}

	if(result != (utf8proc_ssize_t)size) {
		// truncate the buffer
		GenericData new_buffer = realloc(buffer, sizeof(utf8proc_int32_t) * (size_t)result);

		if(!new_buffer) {
			free(buffer);
			return new_simple_http_utf8_data_result_error(TSTR_STATIC_LIT("failed realloc"));
		}
		buffer = new_buffer;
	}

	const Utf8Data utf8_data = {
	    .data = buffer,
	    .size = (size_t)result,
	};

	return new_simple_http_utf8_data_result_ok(utf8_data);
}

void free_utf8_data(Utf8Data data) {
	free(data.data);
}
