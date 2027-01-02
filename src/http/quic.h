#pragma once

#include "utils/utils.h"

#include "all_variants.h"

#include <stdint.h>

#ifdef _SIMPLE_SERVER_QUIC_AVAILABLE

typedef struct QUICSecureContextImpl QUICSecureContext;

typedef struct {
	uint16_t port;
	QUICSecureContext* ctx;
} QUICOptionsImplementation;

GENERATE_VARIANT_ALL_QUIC_OPTIONS()

typedef struct QUICSocketImpl QUICSocketImplementation;

typedef struct {
	QUICSocketImplementation* impl;
} QUICSocket;

#endif
