

#include "./data.h"
#include "utils/clock.h"
#include "utils/log.h"

#include <fcntl.h>
#include <pthread.h>

TVEC_IMPLEMENT_VEC_TYPE_EXTENDED(ConnectionDescriptor*, ConnectionDescriptorPtr)

// the timeout is 30 seconds
#define DATA_CONNECTION_WAIT_FOR_INTERNAL_NEGOTIATION_TIMEOUT_S_D 30.0

typedef struct {
	DataConnection* associated_connection;
	FTPPortField port;
	bool available;
	bool reserved;
} PortMetadata;

TVEC_DEFINE_AND_IMPLEMENT_VEC_TYPE_EXTENDED(DataConnection*, DataConnectionPtr)

typedef TVEC_TYPENAME(DataConnectionPtr) DataConnections;

struct DataControllerImpl {
	pthread_mutex_t mutex;
	// connections
	DataConnections connections;
	// (passive)ports
	PortMetadata* ports;
	size_t port_amount;
};

/**
 * @enum value
 *
 * @note this could be a mask / flag, but it also works like this
 */
typedef enum C_23_NARROW_ENUM_TO(uint8_t) {
	DataConnectionStateEmpty = 0,
	DataConnectionStateHasDescriptor,
	DataConnectionStateHasAssociatedControl,
	DataConnectionStateHasBoth
} DataConnectionState;

typedef enum C_23_NARROW_ENUM_TO(uint8_t) {
	DataConnectionControlStateMissing = 0,
	DataConnectionControlStateRetrieved,
	DataConnectionControlStateSending,
	DataConnectionControlStateShouldClose,
	DataConnectionControlStateError
} DataConnectionControlState;

GENERATE_VARIANT_ALL_CONNECTION_TYPE_IDENTIFIER()

typedef struct {
	int sock_fd;
	struct sockaddr_in* connect_addr;
} ActiveResumeDataImpl;

typedef struct {
	int sock_fd;
} ActiveConnectedDataImpl;

GENERATE_VARIANT_ALL_ACTIVE_CONNECTION_DATA()

struct DataConnectionImpl {
	DataConnectionState state;
	DataConnectionControlState control_state;
	Time last_change;
	// data, dependend on state
	ConnectionDescriptor* descriptor;
	ConnectionTypeIdentifier identifier;
	// TODO(Totto): move into another variant, so that access is correct!
	//  active only data
	ActiveConnectionData* active_data;
	// passive only data
	pthread_t associated_thread;
};

static void free_active_data(ActiveConnectionData* data) {

	if(data == NULL) {
		return;
	}

	IF_ACTIVE_CONNECTION_DATA_IS_RESUMED_CONST(*data) {
		free(resumed.connect_addr);
	}

	free(data);
}

static void free_data_connection(DataConnection* connection) {

	if(connection == NULL) {
		return;
	}

	IF_CONNECTION_TYPE_IDENTIFIER_IS_ACTIVE_IGN(connection->identifier) {
		free_active_data(connection->active_data);
		//
	}

	free(connection);
}

static void free_data_connections(DataConnections connections) {

	for(size_t i = 0; i < TVEC_LENGTH(DataConnectionPtr, connections); ++i) {
		DataConnection* entry = TVEC_AT(DataConnectionPtr, connections, i);
		free_data_connection(entry);
	}
}

DataController* initialize_data_controller(size_t passive_port_amount) {

	DataController* controller = malloc(sizeof(DataController));

	if(!controller) {
		return NULL;
	}

	int result = pthread_mutex_init(&controller->mutex, NULL);
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to initialize the mutex for the data controller",
	    free(controller);
	    return NULL;);

	controller->connections = TVEC_EMPTY(DataConnectionPtr);

	controller->port_amount = passive_port_amount;
	// TODO(Totto): use C_SIMPLE_HTTP_NEW or C_SIMPLE_HTTP_NEW_ARRAY for allocation
	PortMetadata* ports = (PortMetadata*)malloc(sizeof(PortMetadata) * passive_port_amount);

	if(!ports) {
		return NULL;
	}

	controller->ports = ports;
	for(size_t i = 0; i < controller->port_amount; ++i) {
		controller->ports[i].available = false;
		controller->ports[i].reserved = false;
		controller->ports[i].port = 0;
		controller->ports[i].associated_connection = NULL;
	}

	return controller;
}

NODISCARD bool data_connection_set_port_as_available(DataController* data_controller, size_t index,
                                                     FTPPortField port) {
	int result = pthread_mutex_lock(&data_controller->mutex);
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to lock the mutex for the data_controller",
	    return false;);

	bool success = false;

	{

		if(index >= data_controller->port_amount) {
			success = false;
			goto cleanup;
		}

		data_controller->ports[index].available = true;
		data_controller->ports[index].port = port;
		success = true;
	}

cleanup:
	result = pthread_mutex_unlock(&data_controller->mutex);
	// TODO(Totto): better report error
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to unlock the mutex for the data_controller",
	    return false;);

	return success;
}

// NOTE: nts_internal_ stands for non thread safe internal

NODISCARD static bool nts_internal_set_last_change_to_now(DataConnection* connection) {
	Time current_time;
	bool clock_result = get_monotonic_time(&current_time);

	if(!clock_result) {
		LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
		            "Getting the time failed: %s\n", strerror(errno));
		return false;
	}

	connection->last_change = current_time;

	return true;
}

NODISCARD DataConnection*
get_data_connection_for_data_thread_or_add_passive(DataController* const data_controller,
                                                   size_t port_index) {

	int result = pthread_mutex_lock(&data_controller->mutex);
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to lock the mutex for the data_controller",
	    return NULL;);

	DataConnection* connection = NULL;

	{

		if(port_index >= data_controller->port_amount) {
			goto cleanup;
		}

		PortMetadata* port_metadata = &data_controller->ports[port_index];

		for(size_t i = 0; i < TVEC_LENGTH(DataConnectionPtr, data_controller->connections); ++i) {

			DataConnection* current_conn =
			    TVEC_AT(DataConnectionPtr, data_controller->connections, i);

			IF_CONNECTION_TYPE_IDENTIFIER_IS_PASSIVE_CONST(current_conn->identifier) {
				if(passive.port == port_metadata->port) {
					connection = current_conn;

					if(port_metadata->associated_connection == NULL) {
						port_metadata->associated_connection = current_conn;
					}
					break;
				}
			}
		}

		if(connection == NULL) {

			connection = (DataConnection*)malloc(sizeof(DataConnection));

			if(!connection) {
				goto cleanup;
			}

			// NOTE: no check is performed, if this is a duplicate

			connection->identifier = new_connection_type_identifier_passive(port_metadata->port);
			connection->state = DataConnectionStateEmpty;
			connection->descriptor = NULL;
			connection->control_state = DataConnectionControlStateMissing;
			connection->associated_thread = 0;
			if(!nts_internal_set_last_change_to_now(connection)) {
				free(connection);
				connection = NULL;
				goto cleanup;
			}

			if(port_metadata->associated_connection == NULL) {
				port_metadata->associated_connection = connection;
			}

			TvecResult res =
			    TVEC_PUSH(DataConnectionPtr, &data_controller->connections, connection);

			if(res != TvecResultOk) { // NOLINT(readability-implicit-bool-conversion)
				free_data_connection(connection);
				free_data_connections(data_controller->connections);
				connection = NULL;
				goto cleanup;
			}
		}
	}

cleanup:
	result = pthread_mutex_unlock(&data_controller->mutex);
	// TODO(Totto): better report error
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to unlock the mutex for the data_controller",
	    return NULL;);

	return connection;
}

bool data_controller_add_descriptor(DataController* data_controller,
                                    DataConnection* data_connection,
                                    ConnectionDescriptor* descriptor) {

	int result = pthread_mutex_lock(&data_controller->mutex);
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to lock the mutex for the data_controller",
	    return NULL;);

	bool success = false;

	// NOTE: no check is performed, if the data_connection is actually inside the
	// data_controller->connections

	{

		switch(data_connection->state) {
			case DataConnectionStateEmpty:
			case DataConnectionStateHasAssociatedControl: {
				data_connection->descriptor = descriptor;
				if(!nts_internal_set_last_change_to_now(data_connection)) {
					success = false;
					break;
				}

				success = true;
				data_connection->state =
				    data_connection->state == DataConnectionStateHasAssociatedControl
				        ? DataConnectionStateHasBoth
				        : DataConnectionStateHasDescriptor;

				// TODO(Totto): maybe use this instead of signals:
				// https://linux.die.net/man/2/eventfd2

				if(data_connection->associated_thread != 0) {

					int pthread_res = pthread_kill(data_connection->associated_thread,
					                               FTP_PASSIVE_DATA_CONNECTION_SIGNAL);

					CHECK_FOR_THREAD_ERROR(
					    pthread_res,
					    "An Error occurred while trying to send a signal to the data "
					    "connections associated thread",
					    goto break_lbl;);
				}

				break;

			break_lbl:
				success = false;
				break;
			}
			case DataConnectionStateHasDescriptor:
			case DataConnectionStateHasBoth:
			default: {
				success = false;
				break;
			}
		}
	}

	result = pthread_mutex_unlock(&data_controller->mutex);
	// TODO(Totto): better report error
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to unlock the mutex for the data_controller",
	    return NULL;);

	return success;
}

NODISCARD static bool nts_internal_should_close_connection(DataConnection* connection) {

	if(connection->state != DataConnectionStateHasBoth) {

		// Check timeout

		Time current_time;
		bool clock_result = get_monotonic_time(&current_time);

		if(!clock_result) {
			return false;
		}

		// same as: current_time - last_change;
		double diff_time = time_diff_in_exact_seconds(current_time, connection->last_change);

		return (diff_time >= DATA_CONNECTION_WAIT_FOR_INTERNAL_NEGOTIATION_TIMEOUT_S_D);
	}

	if(connection->control_state == DataConnectionControlStateShouldClose ||
	   connection->control_state == DataConnectionControlStateError) {
		return true;
	}

	return false;
}

NODISCARD static ConnectionsToClose*
nts_internal_data_connections_to_close(DataController* const data_controller,
                                       DataConnection* filter) {
	ConnectionsToClose* connections_to_close = malloc(sizeof(ConnectionsToClose));

	if(connections_to_close == NULL) {
		goto cleanup;
	}
	*connections_to_close = TVEC_EMPTY(ConnectionDescriptorPtr);

	const DataConnections old_connections = data_controller->connections;

	DataConnections new_connections = TVEC_EMPTY(DataConnectionPtr);

	{

		for(size_t i = 0; i < TVEC_LENGTH(DataConnectionPtr, old_connections); ++i) {

			DataConnection* current_conn =
			    TVEC_AT(DataConnectionPtr, data_controller->connections, i);

			if(nts_internal_should_close_connection( // NOLINT(readability-implicit-bool-conversion)
			       current_conn) &&
			   (filter == NULL || current_conn == filter)) {

				IF_CONNECTION_TYPE_IDENTIFIER_IS_PASSIVE_IGN(current_conn->identifier) {
					// dealloc port

					bool port_found = false;

					for(size_t port_idx = 0; port_idx < data_controller->port_amount; ++port_idx) {
						PortMetadata* port_metadata = &data_controller->ports[port_idx];
						if(port_metadata->associated_connection == current_conn) {
							port_found = true;

							port_metadata->associated_connection = NULL,
							port_metadata->reserved = false;

							break;
						}
					}

					if(!port_found) {
						LOG_MESSAGE_SIMPLE(LogLevelError, "Error in closing connection, couldn't "
						                                  "find passive port metadata to clean!\n");
					}
				}

				const TvecResult push_res = TVEC_PUSH(ConnectionDescriptorPtr, connections_to_close,
				                                      current_conn->descriptor);
				OOM_ASSERT(push_res == TvecResultOk, "Vec push error");
			} else {

				const TvecResult push_res =
				    TVEC_PUSH(DataConnectionPtr, &new_connections, current_conn);
				OOM_ASSERT(push_res == TvecResultOk, "Vec push error");
			}
		}

		free_data_connections(old_connections);
		data_controller->connections = new_connections;
	}

cleanup:
	return connections_to_close;
}

ConnectionsToClose* data_connections_to_close(DataController* data_controller) {
	int result = pthread_mutex_lock(&data_controller->mutex);
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to lock the mutex for the data_controller",
	    return NULL;);

	ConnectionsToClose* connections = nts_internal_data_connections_to_close(data_controller, NULL);

	result = pthread_mutex_unlock(&data_controller->mutex);
	// TODO(Totto): better report error
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to unlock the mutex for the data_controller",
	    return NULL;);

	return connections;
}

NODISCARD static ConnectionTypeIdentifier
nts_internal_conn_identifier_from_settings(FTPDataSettings settings) {

	switch(settings.mode) {
		case FtpDataModeActive: {
			return new_connection_type_identifier_active(settings.addr);
		}
		case FtpDataModePassive: {
			return new_connection_type_identifier_passive(settings.addr.port);
		}
		case FtpDataModeNone:
		default: {
			// TODO: what does this mean, check everywhere were we check for passive connection, as
			// previously we used passive + port : 0 as the auto mode!!
			return new_connection_type_identifier_automatic();
		}
	}
}

NODISCARD static bool
nts_internal_try_if_active_connection_is_connected(ActiveConnectionData* const active_conn_data) {

	IF_ACTIVE_CONNECTION_DATA_IS_CONNECTED_IGN(*active_conn_data) {
		return true;
	}

	const ActiveResumeDataImpl* const resume_data =
	    active_connection_data_get_as_resumed_const_ref(active_conn_data);

	int result = connect(resume_data->sock_fd, (struct sockaddr*)resume_data->connect_addr,
	                     sizeof(*resume_data->connect_addr));

	if(result == 0) {
		goto connected;
	}

	// previous connect calls aare not yet completed
	if(errno == EALREADY) {
		return true;
	}

	// the connection can't be completed atm
	if(errno == EINPROGRESS) {
		return true;
	}

	// ignore signals and just wait for the next call
	if(errno == EINTR) {
		return true;
	}

	if(errno == EISCONN) {
		goto connected;
	}

	// unexpected errno
	return false;

connected:

	const ActiveConnectedDataImpl active_data = {.sock_fd = resume_data->sock_fd};
	free(resume_data->connect_addr);

	*active_conn_data = new_active_connection_data_connected(active_data);

	return true;
}

NODISCARD static ActiveConnectionData*
nts_internal_setup_new_active_connection(FTPConnectAddr addr) {

	ActiveConnectionData* active_conn_data =
	    (ActiveConnectionData*)malloc(sizeof(ActiveConnectionData));

	if(!active_conn_data) {
		return NULL;
	}

#ifdef __linux
	int sock_fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
	CHECK_FOR_ERROR(sock_fd, "While Trying to create a active connection", {
		free(active_conn_data);
		return NULL;
	});
#else
	int sock_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	CHECK_FOR_ERROR(sock_fd, "While Trying to create a active connection", return NULL;);

	int fcntl_flags = fcntl(sock_fd, F_GETFL, 0);
	fcntl(sock_fd, F_SETFL, fcntl_flags | O_NONBLOCK);
#endif

	struct sockaddr_in* connect_addr = (struct sockaddr_in*)malloc(sizeof(struct sockaddr_in));

	*connect_addr = ZERO_STRUCT(struct sockaddr_in);

	connect_addr->sin_family = AF_INET;
	// hto functions are used for networking, since there every number is BIG ENDIAN and linux
	// has Little Endian
	connect_addr->sin_port = htons(addr.port);

	connect_addr->sin_addr = addr.addr.underlying;

	*active_conn_data = new_active_connection_data_resumed(
	    (ActiveResumeDataImpl){.sock_fd = sock_fd, .connect_addr = connect_addr});

	if(!nts_internal_try_if_active_connection_is_connected(active_conn_data)) {
		free(active_conn_data);
		return NULL;
	}

	return active_conn_data;
}

NODISCARD static bool nts_internal_addr_eq(FTPConnectAddr addr1, FTPConnectAddr addr2) {
	// NOTE: only port and address are compared

	if(addr1.port != addr2.port) {
		return false;
	}

	return addr1.addr.underlying.s_addr == addr2.addr.underlying.s_addr;
}

NODISCARD static bool nts_internal_conn_identifier_eq(ConnectionTypeIdentifier ident1,
                                                      ConnectionTypeIdentifier ident2) {

	SWITCH_CONNECTION_TYPE_IDENTIFIER(ident1) {
		CASE_CONNECTION_TYPE_IDENTIFIER_IS_ACTIVE_CONST(ident1, active_1) {

			IF_CONNECTION_TYPE_IDENTIFIER_IS_ACTIVE_CONST(ident2, active_2) {
				return nts_internal_addr_eq(active_1.addr, active_2.addr);
			}

			return false;
		}
		VARIANT_CASE_END();
		CASE_CONNECTION_TYPE_IDENTIFIER_IS_PASSIVE_CONST(ident1, passive_1) {

			IF_CONNECTION_TYPE_IDENTIFIER_IS_PASSIVE_CONST(ident2, passive_2) {

				return passive_1.port == passive_2.port;
			}

			return false;
		}
		VARIANT_CASE_END();
		CASE_CONNECTION_TYPE_IDENTIFIER_IS_AUTOMATIC() {

			IF_CONNECTION_TYPE_IDENTIFIER_IS_AUTOMATIC(ident2) {
				return true;
			}

			return false;
		}
		VARIANT_CASE_END();
		default: {
			return false;
		}
	}
}

NODISCARD DataConnection*
get_data_connection_for_control_thread_or_add(DataController* const data_controller,
                                              FTPDataSettings settings) {

	int result = pthread_mutex_lock(&data_controller->mutex);
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to lock the mutex for the data_controller",
	    return NULL;);

	DataConnection* connection = NULL;

	{

		const ConnectionTypeIdentifier identifier =
		    nts_internal_conn_identifier_from_settings(settings);

		IF_CONNECTION_TYPE_IDENTIFIER_IS_PASSIVE_CONST(identifier) {
			if(passive.port == 0) {
				goto cleanup;
			}
		}

		// TODO: is this correct here?!
		IF_CONNECTION_TYPE_IDENTIFIER_IS_AUTOMATIC(identifier) {
			goto cleanup;
		}

		for(size_t i = 0; i < TVEC_LENGTH(DataConnectionPtr, data_controller->connections); ++i) {

			DataConnection* current_conn =
			    TVEC_AT(DataConnectionPtr, data_controller->connections, i);

			if(nts_internal_conn_identifier_eq(current_conn->identifier, identifier)) {
				connection = current_conn;

				switch(connection->state) {

					case DataConnectionStateEmpty: {
						connection->state = DataConnectionStateHasAssociatedControl;
						// an error here means not the world end
						bool ignore = nts_internal_set_last_change_to_now(connection);
						UNUSED(ignore);
						connection->associated_thread = pthread_self();
						connection = NULL;
						break;
					}
					case DataConnectionStateHasDescriptor: {
						connection->state = DataConnectionStateHasBoth;
						connection->control_state = DataConnectionControlStateRetrieved;
						connection->associated_thread = pthread_self();
						break;
					}
					case DataConnectionStateHasAssociatedControl: {
						connection = NULL;
						break;
					}
					case DataConnectionStateHasBoth: {
						connection->control_state = DataConnectionControlStateRetrieved;
						connection->associated_thread = pthread_self();
						break;
					}
				}

				IF_CONNECTION_TYPE_IDENTIFIER_IS_ACTIVE_IGN(current_conn->identifier) {
					// TODO(Totto): use variant rather than manual access to always present field
					if(current_conn->active_data != NULL) {

						if(!nts_internal_try_if_active_connection_is_connected(
						       current_conn->active_data)) {
							goto cleanup;
						}

						IF_ACTIVE_CONNECTION_DATA_IS_CONNECTED_CONST(*(current_conn->active_data)) {
							connection = current_conn;
							connection->state = DataConnectionStateHasBoth;
							connection->control_state = DataConnectionControlStateRetrieved;
							bool ignore = nts_internal_set_last_change_to_now(connection);
							UNUSED(ignore);

							// TODO(Totto): where do we get eventual ssl conetxts here?
							const SecureOptions* const options = initialize_secure_options(
							    false, tstr_static_null(), tstr_static_null());

							ConnectionContext* context = get_connection_context(options);

							ConnectionDescriptor* const descriptor =
							    get_connection_descriptor(context, connected.sock_fd);

							connection->descriptor = descriptor;
							// TODO(Totto): free appropriately
							connection->active_data = NULL;
							goto cleanup;
						}
					}
				}

				goto cleanup;
			}
		}

		// add a new one!
		{

			DataConnection* new_connection = (DataConnection*)malloc(sizeof(DataConnection));

			if(!new_connection) {
				goto cleanup;
			}

			new_connection->identifier = identifier;
			new_connection->state = DataConnectionStateHasAssociatedControl;
			new_connection->descriptor = NULL;
			new_connection->control_state = DataConnectionControlStateMissing;
			new_connection->associated_thread = pthread_self();
			new_connection->active_data = NULL;

			if(!nts_internal_set_last_change_to_now(new_connection)) {
				free(new_connection);
				new_connection = NULL;
				goto cleanup;
			}

			TvecResult res =
			    TVEC_PUSH(DataConnectionPtr, &data_controller->connections, new_connection);

			if(res != TvecResultOk) { // NOLINT(readability-implicit-bool-conversion)
				free_data_connection(new_connection);
				free_data_connections(data_controller->connections);
				new_connection = NULL;
				goto cleanup;
			}

			connection = NULL;

			IF_CONNECTION_TYPE_IDENTIFIER_IS_ACTIVE_CONST(identifier) {

				// setup connect_data

				ActiveConnectionData* const active_data =
				    nts_internal_setup_new_active_connection(active.addr);

				if(active_data == NULL) {
					goto cleanup;
				}

				new_connection->active_data = active_data;

				IF_ACTIVE_CONNECTION_DATA_IS_CONNECTED_IGN(*(new_connection->active_data)) {
					connection = new_connection;
					connection->state = DataConnectionStateHasBoth;
					connection->control_state = DataConnectionControlStateRetrieved;
					bool ignore = nts_internal_set_last_change_to_now(connection);
					UNUSED(ignore);
					goto cleanup;
				}
			}
		}
	}

cleanup:
	result = pthread_mutex_unlock(&data_controller->mutex);
	// TODO(Totto): better report error
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to unlock the mutex for the data_controller",
	    return NULL;);

	return connection;
}

NODISCARD ConnectionDescriptor*
data_connection_get_descriptor_to_send_to(DataController* data_controller,
                                          DataConnection* connection) {

	int result = pthread_mutex_lock(&data_controller->mutex);
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to lock the mutex for the data_controller",
	    return NULL;);

	ConnectionDescriptor* descriptor = NULL;

	{

		if(connection->state != DataConnectionStateHasBoth) {
			descriptor = NULL;
			connection->control_state = DataConnectionControlStateError;
			goto cleanup;
		}

		if(connection->control_state != DataConnectionControlStateRetrieved) {
			descriptor = NULL;
			connection->control_state = DataConnectionControlStateError;
			goto cleanup;
		}

		descriptor = connection->descriptor;
		connection->control_state = DataConnectionControlStateSending;
	}
cleanup:

	result = pthread_mutex_unlock(&data_controller->mutex);
	// TODO(Totto): better report error
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to unlock the mutex for the data_controller",
	    return NULL;);

	return descriptor;
}

static void free_connections_to_close(ConnectionsToClose* connections_to_close) {
	TVEC_FREE(ConnectionDescriptorPtr, connections_to_close);
	free(connections_to_close);
}

NODISCARD static bool nts_internal_close_connection(DataController* data_controller,
                                                    DataConnection* connection) {

	ConnectionsToClose* connections_to_close =
	    nts_internal_data_connections_to_close(data_controller, connection);

	if(TVEC_LENGTH(ConnectionDescriptorPtr, *connections_to_close) > 1) {
		LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
		                   "ASSERT: maximal one connection should be closed, if we set a filter\n");

		free_connections_to_close(connections_to_close);
		return false;
	}

	for(size_t i = 0; i < TVEC_LENGTH(ConnectionDescriptorPtr, *connections_to_close); ++i) {
		ConnectionDescriptor* connection_to_close =
		    TVEC_AT(ConnectionDescriptorPtr, *connections_to_close, i);
		const GenericResult _ = close_connection_descriptor(connection_to_close);
		UNUSED(_);
	}

	free_connections_to_close(connections_to_close);
	return true;
}

NODISCARD bool data_connection_close(DataController* data_controller, DataConnection* connection) {

	int result = pthread_mutex_lock(&data_controller->mutex);
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to lock the mutex for the data_controller",
	    return false;);

	bool success = true;

	{

		if(connection->state != DataConnectionStateHasBoth) {
			success = false;
			connection->control_state = DataConnectionControlStateError;
			goto cleanup;
		}

		if(connection->control_state != DataConnectionControlStateSending) {
			success = false;
			connection->control_state = DataConnectionControlStateError;
			goto cleanup;
		}

		connection->control_state = DataConnectionControlStateShouldClose;

		success = nts_internal_close_connection(data_controller, connection);
	}
cleanup:

	result = pthread_mutex_unlock(&data_controller->mutex);
	// TODO(Totto): better report error
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to unlock the mutex for the data_controller",
	    return false;);

	return success;
}

FTPPortField get_available_port_for_passive_mode(DataController* data_controller) {

	int result = pthread_mutex_lock(&data_controller->mutex);
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to lock the mutex for the data_controller",
	    return false;);

	FTPPortField resulting_port = 0;

	{

		for(size_t i = 0; i < data_controller->port_amount; ++i) {
			if(!data_controller->ports[i].available) {
				continue;
			}

			if(data_controller->ports[i].reserved) {
				continue;
			}

			data_controller->ports[i].reserved = true;
			resulting_port = data_controller->ports[i].port;
			break;
		}
	}

	result = pthread_mutex_unlock(&data_controller->mutex);
	// TODO(Totto): better report error
	CHECK_FOR_THREAD_ERROR(
	    result, "An Error occurred while trying to unlock the mutex for the data_controller",
	    return false;);

	return resulting_port;
}
