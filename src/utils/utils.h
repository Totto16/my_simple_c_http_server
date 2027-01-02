
#pragma once

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// see https://clang.llvm.org/docs/AttributeReference.html#nullability-attributes

#if defined(__GNUC__) || defined(__clang__)
	#if defined(__clang__)
		#define NULLABLE _Nullable
		#define NON_NULLABLE _Nonnull
		#define NO_NULLABLE_INFO _Null_unspecified
	#else
		#define NULLABLE
		#define NON_NULLABLE
		#define NO_NULLABLE_INFO
	#endif

	#define OUT_PARAM(type) type* NON_NULLABLE
	#define DEFAULT_PARAM(type) type* NO_NULLABLE_INFO
#elif defined(_MSC_VER)
	#define NULLABLE
	#define NON_NULLABLE
	#define NO_NULLABLE_INFO

	#define OUT_PARAM(type) _Out_ type*
	#define DEFAULT_PARAM(type) type*

#else
	#define NULLABLE
	#define NON_NULLABLE
	#define NO_NULLABLE_INFO

	#define OUT_PARAM(type) type*
	#define DEFAULT_PARAM(type) type*
#endif

#if _SIMPLE_SERVER_COMPILE_WITH_NARROWED_ENUMS
	#define C_23_NARROW_ENUM_TO(x) : x
	#define C_23_ENUM_TYPE(x) x

	#define VARIANT_IMPL_ALL_USE_NARROWED_ENUMS 1
#else
	#define C_23_NARROW_ENUM_TO(x)
	#define C_23_ENUM_TYPE(x) int

	#define VARIANT_IMPL_ALL_USE_NARROWED_ENUMS 0
#endif

#define VARIANT_IMPL_ALL_VARIANTS_COMPILED_WITH_NARROWED_ENUMS VARIANT_IMPL_ALL_USE_NARROWED_ENUMS
#define VARIANT_IMPL_GENERATED_VARIANTS_COMPILED_WITH_NARROWED_ENUMS \
	VARIANT_IMPL_ALL_USE_NARROWED_ENUMS

#ifdef __cplusplus
}
#endif

#include "all_variants.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__clang__)
    // see: https://clang.llvm.org/docs/AttributeReference.html#flag-enum
	#define ENUM_IS_MASK __attribute__((flag_enum))
#else
	#define ENUM_IS_MASK
#endif

#if (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202000) || __cplusplus
	#define NODISCARD [[nodiscard]]
	#define MAYBE_UNUSED [[maybe_unused]]
#else
    // see e.g. https://www.gnu.org/software/gnulib/manual/html_node/Attributes.html
	#define NODISCARD __attribute__((__warn_unused_result__))
	#define MAYBE_UNUSED __attribute__((__unused__))
#endif

#define UNUSED(v) ((void)(v))

/**
 * @enum value
 */
typedef enum C_23_NARROW_ENUM_TO(uint8_t) {
	ExitCodeFailure = EXIT_FAILURE,
	ExitCodeSuccess = EXIT_SUCCESS,
} ExitCode;

// cool trick from here:
// https://stackoverflow.com/questions/777261/avoiding-unused-variables-warnings-when-using-assert-in-a-release-build
#ifdef NDEBUG
	#define ASSERT(x) /* NOLINT(readability-identifier-naming) */ \
		do { \
			UNUSED((x)); \
		} while(false)

	#undef assert

	#define UNREACHABLE() \
		do { \
			fprintf(stderr, "[%s %s:%d]: UNREACHABLE\n", __func__, __FILE__, __LINE__); \
			exit(ExitCodeFailure); \
		} while(false)

	#define OOM_ASSERT(value, message) \
		do { \
			if(!(value)) { \
				fprintf(stderr, "[%s %s:%d]: OOM: %s\n", __func__, __FILE__, __LINE__, (message)); \
				exit(ExitCodeFailure); \
			} \
		} while(false)

#else
	#include <assert.h>

	#define ASSERT(x) assert(x)

	#define UNREACHABLE() \
		do { \
			ASSERT(false && "UNREACHABLE"); /* NOLINT(cert-dcl03-c,misc-static-assert) */ \
		} while(false)

	#define OOM_ASSERT(value, message) \
		do { \
			ASSERT((value) && (message)); /* NOLINT(cert-dcl03-c,misc-static-assert) */ \
		} while(false)

#endif

// simple error helper macro, with some more used "overloads"
#define CHECK_FOR_ERROR(toCheck, errorString, statement) \
	do { \
		if((toCheck) == -1) { \
			LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation), "%s: %s\n", \
			            errorString, strerror(errno)); \
			statement; \
		} \
	} while(false)

#define CHECK_FOR_THREAD_ERROR(toCheck, errorString, statement) \
	do { \
		if((toCheck) != 0) { \
			/*pthread function don't set errno, but return the error value \
			 * directly*/ \
			LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation), "%s: %s\n", \
			            errorString, strerror(toCheck)); \
			statement; \
		} \
	} while(false)

#define CHECK_RESULT_FOR_THREAD_ERROR(errorString, statement) \
	CHECK_FOR_THREAD_ERROR(result, errorString, statement)

// a hacky but good and understandable way that is used with pthread functions
// to annotate which type the really represent
#define ANY void*

// Type helper for readability
#define ANY_TYPE(type) ANY

#define ANY_RETURN(val) ((ANY)(val) /*NOLINT(performance-no-int-to-ptr)*/)

#define TRTTI_PTR(Type) RTTIAnnotatedPtr

typedef void* GenericData;
typedef const void* GenericDataConst;

// uses snprintf feature with passing NULL,0 as first two arguments to automatically determine the
// required buffer size, for more read man page
// for variadic functions its easier to use macro
// magic, attention, use this function in the right way, you have to prepare a char* that is set to
// null, then it works best! snprintf is safer then sprintf, since it guarantees some things, also
// it has a failure indicator
#define FORMAT_STRING_IMPL(toStore, statement, logger_fn, format, ...) \
	{ \
		char* internalBuffer = *toStore; \
		if(internalBuffer != NULL) { \
			free(internalBuffer); \
		} \
		const LibCInt toWrite = snprintf(NULL, 0, format, __VA_ARGS__) + 1; \
		if(toWrite < 0) { \
			logger_fn("snprintf Internal error: negative value returned: %d\n", toWrite); \
			statement \
		} \
		internalBuffer = (char*)malloc((size_t)toWrite * sizeof(char)); \
		if(!internalBuffer) { \
			logger_fn("Couldn't allocate memory for %d bytes!\n", toWrite); \
			statement \
		} \
		const LibCInt written = snprintf(internalBuffer, (size_t)toWrite, format, __VA_ARGS__); \
		if(written >= toWrite) { \
			logger_fn("snprintf did write more bytes then it had space in the buffer, available " \
			          "space: '%d', actually written: '%d'!\n", \
			          (toWrite) - 1, written); \
			free(internalBuffer); \
			statement \
		} \
		*toStore = internalBuffer; \
	} \
	if(*toStore == NULL) { \
		logger_fn("snprintf Macro gone wrong: '%s' is pointing to NULL!\n", #toStore); \
		statement \
	}

#define FORMAT_STRING(toStore, statement, format, ...) \
	FORMAT_STRING_IMPL(toStore, statement, IMPL_LOGGER_DEFAULT, format, __VA_ARGS__)

#define IMPL_LOGGER_DEFAULT(format, ...) \
	LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelWarn, LogPrintLocation), format, __VA_ARGS__)

#define IMPL_STDERR_LOGGER(format, ...) fprintf(stderr, format, __VA_ARGS__)

NODISCARD uint32_t get_random_byte(void);

NODISCARD uint32_t get_random_byte_in_range(uint32_t min, uint32_t max);

GENERATE_VARIANT_ALL_GENERIC_RESULT()

#define GENERIC_RES_OK() new_generic_result_ok()
#define GENERIC_RES_ERR_RAW(err) new_generic_result_error(err)
#define GENERIC_RES_ERR(err) GENERIC_RES_ERR_RAW(TSTR_STATIC_LIT(err))

#define GENERIC_RES_ERR_UNIQUE() GENERIC_RES_ERR("" __FILE__ ":" STRINGIFY(__LINE__))

NODISCARD GenericResult get_random_bytes(size_t size, OUT_PARAM(uint8_t) out_bytes);

#define TSTR_KEYNAME TString

#define STRINGIFY(a) STR_IMPL(a)
#define STR_IMPL(a) #a

#define ZERO_STRUCT(Type) (Type){0}
#define ZERO_ARRAY() {0}

// just annotations
#define MOVE(x) x
#define MOVED(x) x

// just so that I don't add const, when I see the declaration without const xD
#define MUT

// NOTE: these are used for surpressing the clang-tidy error "totto-use-fixed-width-types-var"
// in places, where we interface with libc, it is intentional, that this check doesn't resolves
// aliases, as we intend to use this alias, we can use non-fixed types
typedef char LibCChar;
typedef int LibCInt;
typedef long LibCLong;

#ifdef __cplusplus
}
#endif
