#pragma once

#include <netinet/ip.h>
#include <poll.h>
#include <stdbool.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

// all headers that are needed, so modular dependencies can be solved easily and also some "topics"
// stay in the same file
#include "./quic.h"
#include "./routes.h"
#include "generic/authentication.h"
#include "generic/secure.h"
#include "http/protocol.h"
#include "utils/thread_pool.h"
#include "ws/thread_manager.h"

// some general utils used in more programs, so saved into header!
#include "utils/utils.h"

// specific numbers for the task, these are arbitrary, but suited for that problem

#define HTTP_SOCKET_BACKLOG_SIZE 10

#define HTTP_MAX_QUEUE_SIZE 100

// structs for the listenerThread

typedef struct {
	NativeFd tcp_fd;
	QUICSocket quic;
} HTTPSockets;

typedef struct {
	ThreadPool* pool;
	TQueue* job_id_queue;
	ConnectionContextPtrs contexts;
	HTTPSockets sockets;
	WebSocketThreadManager* web_socket_manager;
	const RouteManager* route_manager;
	LifecycleFunctions fns;
} HTTPThreadArgument;
TRTTI_DECLARE_TYPE_AS_SUPPORTED(HTTPThreadArgument)

typedef struct {
	ConnectionContextPtrs contexts;
	pthread_t listener_thread;
	NativeFd connection_fd;
	WebSocketThreadManager* web_socket_manager;
	const RouteManager* route_manager;
	IPAddress address;
} HTTPConnectionArgument;
TRTTI_DECLARE_TYPE_AS_SUPPORTED(HTTPConnectionArgument)

// the connectionHandler, that ist the thread spawned by the listener, or better said by the thread
// pool, but the listener adds it
// it receives all the necessary information and also handles the html parsing and response

NODISCARD ANY_TYPE(JobError)
    http_socket_connection_handler(ANY_TYPE(HTTPConnectionArgument*) arg, WorkerInfo worker_info);

// this is the function, that runs in the listener, it receives all necessary information
// trough the argument
NODISCARD ANY_TYPE(NULL) http_listener_thread_function(ANY_TYPE(HTTPThreadArgument*) arg);

NODISCARD ExitCode start_http_server(uint16_t port, MOVED(SecureOptions* options),
                                     QUICOptions quic_options,
                                     MOVED(AuthenticationProviders* auth_providers),
                                     MOVED(HTTPRoutes* routes));

void global_initialize_http_global_data(void);

void global_free_http_global_data(void);
