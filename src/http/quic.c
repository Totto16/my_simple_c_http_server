
#include "./quic.h"

#ifndef _SIMPLE_SERVER_QUIC_AVAILABLE
	#error "Only available if QUIC is available"
#endif

#if !defined(_SIMPLE_SERVER_QUIC_IMPLEMENTATION) || \
    (_SIMPLE_SERVER_QUIC_IMPLEMENTATION != 0 && _SIMPLE_SERVER_QUIC_IMPLEMENTATION != 1)
	#error "_SIMPLE_SERVER_QUIC_IMPLEMENTATION not defined or wrong value"
#endif

#if _SIMPLE_SERVER_QUIC_IMPLEMENTATION == 0

	#include <openssl/quic.h>

#elif _SIMPLE_SERVER_QUIC_IMPLEMENTATION == 1
	#error "QUIC via ngtcp2 nto yet implemented"
#endif
