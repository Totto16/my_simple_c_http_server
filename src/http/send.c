#include "./send.h"
#include "./parser.h"
#include "generic/send.h"
#include "http/header.h"
#include "http/mime.h"
#include "http/v2.h"

typedef struct {
	StringBuilder* headers;
	SizedBuffer body;
} Http1ConcattedResponse;

NODISCARD static GenericResult
send_concatted_http1_response_to_connection(const ConnectionDescriptor* const descriptor,

                                            Http1ConcattedResponse* concatted_response) {
	GenericResult result =
	    send_string_builder_to_connection(descriptor, &concatted_response->headers);

	IF_GENERIC_RESULT_IS_ERROR_IGN(result) {
		free(concatted_response);
		return result;
	}

	if(concatted_response->body.data != NULL) {
		result = send_buffer_to_connection(descriptor, concatted_response->body);
	}

	free(concatted_response);

	return result;
}

// may size of uint61_t is 65535 alias 5 chars, + h2="" => 5 + 1 for 0 byte
#define SIZE_OF_GLOBAL_ALT_SVC_DATA ((5 + 1) + 5)

// support h2 alt-sv, populate it once, use it after that
char g_alt_svc_constant_data // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
    [SIZE_OF_GLOBAL_ALT_SVC_DATA] = {'h', '2', '=', '"', 0, 0, 0, 0, 0, '"', '\0'};

void global_setup_port_data(uint16_t port) {
	LibCInt result =
	    snprintf(g_alt_svc_constant_data, SIZE_OF_GLOBAL_ALT_SVC_DATA, "h2=\"%u\"", port);

	assert(result <= SIZE_OF_GLOBAL_ALT_SVC_DATA);
	UNUSED(result);
}

static bool construct_http1_headers_for_request(
    SendSettings send_settings, HttpHeaderFields* const result_header_fields, const tstr mime_type,
    HttpHeaderFields additional_headers, CompressionType compression_format, const SizedBuffer body,
    const HttpStatusCode status) {

	// add standard fields

	{
		// MIME TYPE

		const tstr actual_mime_type =
		    tstr_is_null(&mime_type) // NOLINT(readability-implicit-bool-conversion)
		        ? DEFAULT_MIME_TYPE
		        : mime_type;

		add_http_header_field(result_header_fields,
		                      tstr_from_static_tstr(HTTP_HEADER_NAME(content_type)),
		                      actual_mime_type);
	}

	{
		if(send_settings.protocol_data.version != HTTPProtocolVersion2) {
			// CONTENT LENGTH

			char* content_length_buffer = NULL;
			FORMAT_STRING(&content_length_buffer, return NULL;, "%ld", body.size);

			add_http_header_field(result_header_fields,
			                      tstr_from_static_tstr(HTTP_HEADER_NAME(content_length)),
			                      tstr_own_cstr(content_length_buffer));
		}
	}

	{

		// Eventual Connection header

		// TODO(Totto): once we support http1.1 keepalive, remove this

		if(send_settings.protocol_data.version != HTTPProtocolVersion2 &&
		   status != HttpStatusSwitchingProtocols) {

			add_http_header_field(result_header_fields,
			                      tstr_from_static_tstr(HTTP_HEADER_NAME(connection)),
			                      TSTR_LIT("close"));
		}
	}

	{
		// Server

		const tstr server_value =
		    TSTR_LIT("Simple C HTTP Server: v" STRINGIFY(_SIMPLE_SERVER_VERSION_STRING));

		add_http_header_field(result_header_fields, tstr_from_static_tstr(HTTP_HEADER_NAME(server)),
		                      server_value);
	}

	{
		// Alt-Svc
		// see: https://datatracker.ietf.org/doc/html/rfc7838

		if(send_settings.protocol_data.version != HTTPProtocolVersion2 &&
		   status != HttpStatusSwitchingProtocols) {

			add_http_header_field(result_header_fields,
			                      tstr_from_static_tstr(HTTP_HEADER_NAME(alt_svc)),
			                      tstr_from_static_cstr_with_len(g_alt_svc_constant_data,
			                                                     SIZE_OF_GLOBAL_ALT_SVC_DATA - 1));
		}
	}

	{

		// Content-Encoding

		if(compression_format != CompressionTypeNone) {

			const tstr content_encoding = get_string_for_compress_format(compression_format);

			add_http_header_field(result_header_fields,
			                      tstr_from_static_tstr(HTTP_HEADER_NAME(content_encoding)),
			                      content_encoding);
		}
	}

	size_t current_array_size = TVEC_LENGTH(HttpHeaderField, *result_header_fields);

	size_t additional_headers_size = TVEC_LENGTH(HttpHeaderField, additional_headers);

	const TvecResult push_res = TVEC_RESERVE(HttpHeaderField, result_header_fields,
	                                         current_array_size + additional_headers_size);
	if(push_res != TvecResultOk) { // NOLINT(readability-implicit-bool-conversion)

		if(additional_headers_size > 0) {
			TVEC_FREE(HttpHeaderField, &additional_headers);
		}
		return false;
	}

	for(size_t i = 0; i < additional_headers_size; ++i) {

		HttpHeaderField field = TVEC_AT(HttpHeaderField, additional_headers, i);

		const TvecResult push_res1 = TVEC_PUSH(HttpHeaderField, result_header_fields, field);
		if(push_res1 != TvecResultOk) { // NOLINT(readability-implicit-bool-conversion)

			if(additional_headers_size > 0) {
				TVEC_FREE(HttpHeaderField, &additional_headers);
			}
			return false;
		}
	}

	// if additional Headers are specified free them now
	if(additional_headers_size > 0) {
		TVEC_FREE(HttpHeaderField, &additional_headers);
	}

	return true;
}

static bool construct_http2_headers_for_request(
    SendSettings send_settings, HttpHeaderFields* const result_header_fields, const tstr mime_type,
    HttpHeaderFields additional_headers, CompressionType compression_format, const SizedBuffer body,
    const HttpStatusCode status) {

	*result_header_fields = TVEC_EMPTY(HttpHeaderField);

	char* status_code_buffer = NULL;
	FORMAT_STRING(&status_code_buffer, return false;, "%u", status);

	add_http_header_field(result_header_fields,
	                      tstr_from_static_tstr(HTTP_HEADER_NAME(http2_pseudo_status)),
	                      tstr_own_cstr(status_code_buffer));

	return construct_http1_headers_for_request(send_settings, result_header_fields, mime_type,
	                                           additional_headers, compression_format, body,
	                                           status);
}

typedef struct {
	SizedBuffer hpack_encoded_headers;
	SizedBuffer body;
	Http2Identifier stream_identifier;
} Http2Response;

NODISCARD static GenericResult
send_http2_response_to_connection(const ConnectionDescriptor* const descriptor,

                                  const Http2Response* const response,
                                  HTTP2Context* const context) {

	bool headers_are_end_stream = response->body.data == NULL;

	GenericResult result =
	    http2_send_headers(descriptor, response->stream_identifier, context->settings,
	                       response->hpack_encoded_headers, headers_are_end_stream);

	IF_GENERIC_RESULT_IS_ERROR_IGN(result) {
		return result;
	}

	if(response->body.data != NULL) {
		result = http2_send_data(descriptor, response->stream_identifier, context->settings,
		                         response->body);

		IF_GENERIC_RESULT_IS_ERROR_IGN(result) {
			return result;
		}
	}

	return GENERIC_RES_OK();
}

typedef struct {
	tstr protocol_version;
	tstr status_code_str;
	tstr status_message;
} Http1ResponseLine;

typedef struct {
	Http1ResponseLine response_line;
	HttpHeaderFields header_fields;
} Http1ResponseHead;

typedef struct {
	Http1ResponseHead head;
	SizedBuffer body;
} Http1Response;

static void free_http1_response(Http1Response* response);

#define FREE_AT_END() \
	do { \
		free_http1_response(response); \
	} while(false)

// simple http Response constructor using string builder, headers can be NULL, when header_size is
// also null!
NODISCARD static Http1Response* construct_http1_response(HTTPResponseToSend to_send,
                                                         SendSettings send_settings) {

	Http1Response* response = (Http1Response*)malloc(sizeof(Http1Response));

	if(response == NULL) {
		LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelWarn, LogPrintLocation),
		                   "Couldn't allocate memory!\n");
		return NULL;
	}

	*response = (Http1Response){.head = {.header_fields = TVEC_EMPTY(HttpHeaderField),
	                                     .response_line =
	                                         {
	                                             .protocol_version = tstr_null(),
	                                             .status_code_str = tstr_null(),
	                                             .status_message = tstr_null(),
	                                         }},
	                            .body = (SizedBuffer){.data = NULL, .size = 0}};

	HTTPProtocolVersion version_to_use = send_settings.protocol_data.version;

	const char* protocol_version = get_http_protocol_version_string(version_to_use);

	const char* status_message = get_status_message(to_send.status);

	// using the same trick as before, \0 in the malloced string :)
	char* status_code_buffer = NULL;
	FORMAT_STRING(&status_code_buffer, FREE_AT_END(); return NULL;, "%d", to_send.status);

	response->head.response_line.protocol_version = tstr_from(protocol_version);
	response->head.response_line.status_code_str = tstr_own_cstr(status_code_buffer);
	response->head.response_line.status_message = tstr_from(status_message);

	CompressionType format_used = send_settings.compression_to_use;

	if(to_send.body.content.data) {

		if(format_used != CompressionTypeNone) {

			// here only supported protocols can be used, otherwise previous checks were wrong
			SizedBuffer new_body =
			    compress_buffer_with(to_send.body.content, send_settings.compression_to_use);

			if(!new_body.data) {
				const tstr str = get_string_for_compress_format(send_settings.compression_to_use);

				LOG_MESSAGE(LogLevelError,
				            "An error occurred while compressing the body with the compression "
				            "format " TSTR_FMT "\n",
				            TSTR_FMT_ARGS(str));
				format_used = CompressionTypeNone;
				response->body = to_send.body.content;
			} else {
				response->body = new_body;
				free_sized_buffer(to_send.body.content);
			}
		} else {
			response->body = to_send.body.content;
		}
	} else {
		response->body = to_send.body.content;
		format_used = CompressionTypeNone;
	}

	if(!construct_http1_headers_for_request(send_settings, &(response->head.header_fields),
	                                        to_send.mime_type, to_send.additional_headers,
	                                        format_used, response->body, to_send.status)) {
		// TODO(Totto): free things accordingly
		return NULL;
	}

	if(!to_send.body.send_body_data) {
		free_sized_buffer(response->body);
		response->body = get_empty_sized_buffer();
	}

	// for that the body has to be malloced
	// finally retuning the malloced http_response
	return response;
}

#undef FREE_AT_END

static void free_http2_response(Http2Response* response);

#define FREE_AT_END() \
	do { \
		free_http2_response(response); \
	} while(false)

NODISCARD static Http2Response* construct_http2_response(Http2ContextState* const state,
                                                         HTTPResponseToSend to_send,
                                                         SendSettings send_settings) {

	Http2Response* response = (Http2Response*)malloc(sizeof(Http2Response));

	if(response == NULL) {
		LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelWarn, LogPrintLocation),
		                   "Couldn't allocate memory!\n");
		return NULL;
	}

	*response = (Http2Response){
	    .hpack_encoded_headers = (SizedBuffer){.data = NULL, .size = 0},
	    .body = (SizedBuffer){.data = NULL, .size = 0},
	    .stream_identifier = send_settings.protocol_data.value.v2.stream_identifier,
	};

	CompressionType format_used = send_settings.compression_to_use;

	if(to_send.body.content.data) {

		if(format_used != CompressionTypeNone) {

			// here only supported protocols can be used, otherwise previous checks were wrong
			SizedBuffer new_body =
			    compress_buffer_with(to_send.body.content, send_settings.compression_to_use);

			if(!new_body.data) {
				const tstr str = get_string_for_compress_format(send_settings.compression_to_use);

				LOG_MESSAGE(LogLevelError,
				            "An error occurred while compressing the body with the compression "
				            "format " TSTR_FMT "\n",
				            TSTR_FMT_ARGS(str));
				format_used = CompressionTypeNone;
				response->body = to_send.body.content;
			} else {
				response->body = new_body;
				free_sized_buffer(to_send.body.content);
			}
		} else {
			response->body = to_send.body.content;
		}
	} else {
		response->body = to_send.body.content;
		format_used = CompressionTypeNone;
	}

	HttpHeaderFields result_headers = TVEC_EMPTY(HttpHeaderField);

	if(!construct_http2_headers_for_request(send_settings, &result_headers, to_send.mime_type,
	                                        to_send.additional_headers, format_used, response->body,
	                                        to_send.status)) {

		FREE_AT_END();

		return NULL;
	}

	if(!to_send.body.send_body_data) {
		free_sized_buffer(response->body);
		response->body = get_empty_sized_buffer();
	}

	const Http2HpackCompressOptions default_compress_options = {
	    .huffman_usage = Http2HpackHuffmanUsageAuto,
	    .type = Http2HpackCompressTypeStaticTableUsage,
	    .table_add_type = Http2HpackTableAddTypeCommon,
	};

	response->hpack_encoded_headers = http2_hpack_compress_data(
	    state->hpack_state.compress_state, result_headers, default_compress_options);

	free_http_header_fields(&result_headers);

	if(response->hpack_encoded_headers.data == NULL) {
		FREE_AT_END();
		return NULL;
	}

	// finally retuning the malloced http_response
	return response;
}

#undef FREE_AT_END

#define FREE_AT_END() \
	do { \
		free(concatted_response); \
	} while(false)

// makes a string_builder + a sized body from the HttpResponse, just does the opposite of parsing
// a Request, but with some slight modification
NODISCARD static Http1ConcattedResponse* http1_response_concat(Http1Response* response) {
	Http1ConcattedResponse* concatted_response =
	    (Http1ConcattedResponse*)malloc(sizeof(Http1ConcattedResponse));

	if(response == NULL) {
		FREE_AT_END();
		return NULL;
	}

	if(concatted_response == NULL) {
		return NULL;
	}

	*concatted_response =
	    (Http1ConcattedResponse){.headers = NULL, .body = (SizedBuffer){.data = NULL, .size = 0}};

	StringBuilder* result = string_builder_init();

	STRING_BUILDER_APPENDF(
	    result, FREE_AT_END(); return NULL;
	    , "%s %s %s%s", tstr_cstr(&response->head.response_line.protocol_version),
	    tstr_cstr(&response->head.response_line.status_code_str),
	    tstr_cstr(&response->head.response_line.status_message), HTTP_LINE_SEPERATORS);

	for(size_t i = 0; i < TVEC_LENGTH(HttpHeaderField, response->head.header_fields); ++i) {

		HttpHeaderField entry = TVEC_AT(HttpHeaderField, response->head.header_fields, i);

		STRING_BUILDER_APPENDF(result, FREE_AT_END(); return NULL;
		                       , "%s: %s%s", tstr_cstr(&entry.key), tstr_cstr(&entry.value),
		                       HTTP_LINE_SEPERATORS);
	}

	string_builder_append_single(result, HTTP_LINE_SEPERATORS);

	concatted_response->headers = result;
	concatted_response->body = response->body;

	return concatted_response;
}

#undef FREE_AT_END

static void free_http1_response_line(Http1ResponseLine* line) {
	tstr_free(&line->protocol_version);
	tstr_free(&line->status_code_str);
	tstr_free(&line->status_message);
}

// free the HttpResponse, just freeing everything necessary
static void free_http1_response(Http1Response* response) {
	free_http1_response_line(&(response->head.response_line));
	free_http_header_fields(&response->head.header_fields);

	free_sized_buffer(response->body);

	free(response);
}

static void free_http2_response(Http2Response* response) {
	free_sized_buffer(response->hpack_encoded_headers);
	free_sized_buffer(response->body);

	free(response);
}

NODISCARD static inline GenericResult
send_message_to_connection_http1(const ConnectionDescriptor* descriptor, HTTPResponseToSend to_send,
                                 SendSettings send_settings) {

	Http1Response* http_response = construct_http1_response(to_send, send_settings);

	Http1ConcattedResponse* concatted_response = http1_response_concat(http_response);

	if(!concatted_response) {
		return GENERIC_RES_ERR_UNIQUE();
	}

	GenericResult result =
	    send_concatted_http1_response_to_connection(descriptor, concatted_response);
	// body gets freed
	free_http1_response(http_response);
	return result;
}

NODISCARD static inline GenericResult
send_message_to_connection_http2(HTTP2Context* const context,
                                 const ConnectionDescriptor* descriptor, HTTPResponseToSend to_send,
                                 SendSettings send_settings) {

	Http2Response* http_response =
	    construct_http2_response(&(context->state), to_send, send_settings);

	if(!http_response) {
		return GENERIC_RES_ERR_UNIQUE();
	}

	GenericResult result = send_http2_response_to_connection(descriptor, http_response, context);
	// body gets freed
	free_http2_response(http_response);
	return result;
}

NODISCARD static inline GenericResult
send_message_to_connection(HTTPGeneralContext* const general_context,
                           const ConnectionDescriptor* descriptor, HTTPResponseToSend to_send,
                           SendSettings send_settings) {

	if(send_settings.protocol_data.version == HTTPProtocolVersion2) {
		HTTP2Context* const context = http_general_context_get_http2_context(general_context);
		if(context == NULL) {
			return GENERIC_RES_ERR_UNIQUE();
		}
		return send_message_to_connection_http2(context, descriptor, to_send, send_settings);
	}

	return send_message_to_connection_http1(descriptor, to_send, send_settings);
}

// sends a http message to the connection, takes status and if that special status needs some
// special headers adds them, mimetype can be NULL, then default one is used, see http_protocol.h
// for more
GenericResult send_http_message_to_connection(HTTPGeneralContext* const general_context,
                                              const ConnectionDescriptor* const descriptor,
                                              HTTPResponseToSend to_send,
                                              SendSettings send_settings) {

	return send_message_to_connection(general_context, descriptor, to_send, send_settings);
}

NODISCARD HTTPResponseBody http_response_body_from_static_string(const char* static_string,
                                                                 bool send_body) {
	char* malloced_string = strdup(static_string);

	return http_response_body_from_string(malloced_string, send_body);
}

NODISCARD HTTPResponseBody http_response_body_from_string(char* string, bool send_body) {
	return http_response_body_from_data(string, strlen(string), send_body);
}

NODISCARD HTTPResponseBody http_response_body_from_tstr(tstr* string, bool send_body) {
	return http_response_body_from_data(tstr_data(string), tstr_len(string), send_body);
}

NODISCARD HTTPResponseBody http_response_body_from_string_builder(StringBuilder** string_builder,
                                                                  bool send_body) {
	tstr string_builder_buffer = string_builder_release_into_tstr(string_builder);
	HTTPResponseBody result = http_response_body_from_tstr(&string_builder_buffer, send_body);
	return result;
}

NODISCARD HTTPResponseBody http_response_body_from_data(GenericData data, size_t size,
                                                        bool send_body) {
	return (HTTPResponseBody){.content = (SizedBuffer){.data = data, .size = size},
	                          .send_body_data = send_body};
}

NODISCARD HTTPResponseBody http_response_body_empty(void) {
	return (HTTPResponseBody){.content = get_empty_sized_buffer(), .send_body_data = false};
}
