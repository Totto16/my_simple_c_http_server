

#include "./server.h"
#include "./command.h"
#include "./file_ops.h"
#include "./protocol.h"
#include "./send.h"
#include "./state.h"

#include "generic/helper.h"
#include "generic/send.h"
#include "generic/signal_fd.h"
#include "utils/buffered_reader.h"
#include "utils/clock.h"
#include "utils/errors.h"
#include "utils/log.h"
#include "utils/thread_pool.h"
#include "utils/utils.h"

#include <errno.h>
#include <netinet/ip.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define ANON_USERNAME "anonymous"
#define ALLOW_SSL_AUTO_CONTEXT_REUSE false
#define DEFAULT_PASSIVE_PORT_AMOUNT 10

#ifdef _NO_SIGNAL_HANDLER_TYPED_DEFINED
typedef void (*__sighandler_t)(int);
#endif

TRTTI_IMPLEMENTATION_FOR_TYPE(FTPControlThreadArgument)
TRTTI_IMPLEMENTATION_FOR_TYPE(FTPControlConnectionArgument)
TRTTI_IMPLEMENTATION_FOR_TYPE(FTPDataOrchestratorArgument)
TRTTI_IMPLEMENTATION_FOR_TYPE(FTPDataThreadArgument)

static bool setup_signal_handler_impl_with_handler(int signal_number, __sighandler_t handle) {
	// set up the signal handler
	// just create a sigaction structure, then add the handler
	struct sigaction action = {};

	action.sa_handler = handle;
	// initialize the mask to be empty
	int empty_set_result = sigemptyset(&action.sa_mask);
	sigaddset(&action.sa_mask, signal_number);
	int result1 = sigaction(signal_number, &action, NULL);
	if(result1 < 0 || empty_set_result < 0) {
		LOG_MESSAGE(LogLevelWarn, "Couldn't set signal interception: %s\n", strerror(errno));
		return false;
	}

	return true;
}

static bool setup_signal_handler_impl(int signal_number) {
	return setup_signal_handler_impl_with_handler(signal_number, SIG_IGN);
}

static volatile sig_atomic_t
    g_usr1_signal_received = // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
    0;

// this does some ftp specific stuff, it decreases the value of the interval, so that the next call
// can use the lower value,
NODISCARD static int ftp_specific_time_nanosleep(Time* intervall_in_out) {

	return nanosleep(&intervall_in_out->_impl_value, &intervall_in_out->_impl_value);
}

// only setting the volatile sig_atomic_t g_signal_received' in here
static void usr1_handler(int signal_number) {
	g_usr1_signal_received = signal_number;
}

static bool setup_relevant_signal_handlers(void) {

	if(!setup_signal_handler_impl(SIGPIPE)) {
		return false;
	}

	return setup_signal_handler_impl_with_handler(FTP_PASSIVE_DATA_CONNECTION_SIGNAL, usr1_handler);
}

// the connectionHandler, that ist the thread spawned by the listener, or better said by the thread
// pool, but the listener adds it
// it receives all the necessary information and also handles the html parsing and response

NODISCARD static JobError
ftp_control_socket_connection_handler_impl(FTPControlConnectionArgument* const argument,
                                           WorkerInfo worker_info) {

	ConnectionContext* context =
	    TVEC_AT(ConnectionContextPtr, argument->contexts, worker_info.worker_index);
	char* thread_name_buffer = NULL;
	FORMAT_STRING(&thread_name_buffer, return JobErrorStringFormat;
	              , "connection handler %lu", worker_info.worker_index);
	set_thread_name(thread_name_buffer);

#define FREE_AT_END() \
	do { \
		unset_thread_name(); \
		free(thread_name_buffer); \
	} while(false)

	bool signal_result = setup_relevant_signal_handlers();

	if(!signal_result) {
		FREE_AT_END();
		return JobErrorSigHandler;
	}

	struct sockaddr_in server_addr_raw = ZERO_STRUCT(struct sockaddr_in);
	socklen_t addr_len = sizeof(server_addr_raw);

	// would be better to set cancel state in the right places!!
	int sockname_result =
	    getsockname(argument->connection_fd, (struct sockaddr*)&server_addr_raw, &addr_len);
	if(sockname_result != 0) {
		LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation), "getsockname error: %s\n",
		            strerror(errno));

		FREE_AT_END();
		return JobErrorGetSockName;
	}

	if(addr_len != sizeof(server_addr_raw)) {
		LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
		                   "getsockname has wrong addr_len\n");

		FREE_AT_END();
		return JobErrorGetSockName;
	}

	FTPAddrField server_addr = get_port_info_from_sockaddr(server_addr_raw).addr;

	LOG_MESSAGE_SIMPLE(LogLevelTrace, "Starting Connection handler\n");

	ConnectionDescriptor* const descriptor =
	    get_connection_descriptor(context, argument->connection_fd);

	if(descriptor == NULL) {
		LOG_MESSAGE_SIMPLE(LogLevelError, "get_connection_descriptor failed\n");

		FREE_AT_END();
		return JobErrorDesc;
	}

	BufferedReader* buffered_reader = get_buffered_reader(descriptor);

	if(!buffered_reader) {
		const GenericResult result = send_ftp_message_to_connection_tstr(
		    descriptor, FtpReturnCodeSyntaxError,
		    TSTR_LIT("Request couldn't be read, a connection error occurred!"));

		IF_GENERIC_RESULT_IS_ERROR_CONST(result) {
			LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
			            "Error in sending response: " TSTR_FMT "\n",
			            TSTR_STATIC_FMT_ARGS(error.error));
		}

		goto cleanup;
	}

	const GenericResult hello_result = send_ftp_message_to_connection_tstr(
	    descriptor, FtpReturnCodeSrvcReady, TSTR_LIT("Simple FTP Server"));

	IF_GENERIC_RESULT_IS_ERROR_CONST(hello_result) {
		LOG_MESSAGE(LogLevelError, "Error in sending hello message: " TSTR_FMT "\n",
		            TSTR_STATIC_FMT_ARGS(error.error));
		goto cleanup;
	}

	while(true) {

		// raw_ftp_commands gets freed in here
		FTPCommand* ftp_command = parse_single_ftp_command(buffered_reader);

		// invalidate old data, this makes all alloced data invalid, but it frees some space and the
		// command should have duped the necessary bytes
		buffered_reader_invalidate_old_data(buffered_reader);

		// ftp_commands can be null, then it wasn't parse-able, according to parseMultipleCommands,
		// see there for more information
		if(ftp_command == NULL) {
			const GenericResult result = send_ftp_message_to_connection_tstr(
			    descriptor, FtpReturnCodeSyntaxError, TSTR_LIT("Invalid Command Sequence"));

			IF_GENERIC_RESULT_IS_ERROR_IGN(result) {
				LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
				                   "Error in sending response\n");
				goto cleanup;
			}

			continue;
		}

		bool successfull = ftp_process_command(descriptor, server_addr, argument, ftp_command);
		if(!successfull) {
			break;
		}

		free_ftp_command(ftp_command);
	}

cleanup:
	LOG_MESSAGE_SIMPLE(LogLevelTrace, "Closing Connection\n");
	// finally close the connection
	bool result = finish_buffered_reader(buffered_reader, context, ALLOW_SSL_AUTO_CONTEXT_REUSE);

	if(!result) {
		LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation), "%s: %s\n",
		            "While trying to close the connection descriptor", strerror(errno));
		FREE_AT_END();
		return JobErrorClose;
	}

	// and free the malloced argument
	FREE_AT_END();
	return JobErrorNone;
}

#undef FREE_AT_END

ANY_TYPE(JobError)
ftp_control_socket_connection_handler(TRTTI_PTR(FTPControlConnectionArgument) arg,
                                      WorkerInfo worker_info) {
	FTPControlConnectionArgument* const argument =
	    TRTTI_ANNOTATED_PTR_CAST(FTPControlConnectionArgument, arg);

	const JobError result = ftp_control_socket_connection_handler_impl(argument, worker_info);

	TRTTI_DESTROY(FTPControlConnectionArgument, argument);

	return ANY_RETURN(result);
}

#define SEND_RESPONSE_WITH_ERROR_CHECK(code, msg) \
	do { \
		const GenericResult send_result = \
		    send_ftp_message_to_connection_tstr(descriptor, code, TSTR_LIT(msg)); \
		IF_GENERIC_RESULT_IS_ERROR_CONST(send_result) { \
			LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation), \
			            "Error in sending response: " TSTR_FMT "\n", \
			            TSTR_STATIC_FMT_ARGS(error.error)); \
			return false; \
		} \
	} while(false)

#define SEND_RESPONSE_WITH_ERROR_CHECK_F(code, format, ...) \
	do { \
		StringBuilder* string_builder = string_builder_init(); \
		STRING_BUILDER_APPENDF(string_builder, return false;, format, __VA_ARGS__); \
		const GenericResult send_result = \
		    send_ftp_message_to_connection_sb(descriptor, code, string_builder); \
		IF_GENERIC_RESULT_IS_ERROR_CONST(send_result) { \
			LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation), \
			            "Error in sending response: " TSTR_FMT "\n", \
			            TSTR_STATIC_FMT_ARGS(error.error)); \
			return false; \
		} \
	} while(false)

// the timeout is 15 seconds
#define DATA_CONNECTION_WAIT_TIMEOUT_S_D 15.0

// the interval is 1,4 seconds
#define DATA_CONNECTION_INTERVAL_NS (S_TO_NS(2, uint64_t) / 5)
#define DATA_CONNECTION_INTERVAL_S 1

bool ftp_process_command(ConnectionDescriptor* const descriptor, FTPAddrField server_addr,
                         FTPControlConnectionArgument* argument, const FTPCommand* const command) {

	FTPState* state = argument->state;

	switch(command->type) {
		case FtpCommandUser: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_USER == FTP_COMMAND_TYPE_STRING);

			const tstr* arg = &(command->data.PROPERTY_VALUE_FOR(FTP_COMMAND_TYPE_COMMAND_USER));

			// see https://datatracker.ietf.org/doc/html/rfc1635
			if(tstr_eq_ignore_case_cstr(arg, ANON_USERNAME)) {

				const tstr duped_username = tstr_dup(arg);

				if(tstr_is_null(&duped_username)) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError, "Internal ERROR!");

					return true;
				}

				const AccountOkData ok_data = {.permissions = AccountPermissionsRead,
				                               .username = duped_username};

				free_account_data(state->account);
				*state->account = new_account_info_ok(ok_data);

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeUserLoggedIn, "Logged In as anon!");

				return true;
			}

			const tstr duped_username = tstr_dup(arg);

			if(tstr_is_null(&duped_username)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError, "Internal ERROR!");

				return true;
			}

			free_account_data(state->account);

			*state->account = new_account_info_only_user(duped_username);

			SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNeedPswd, "Need Password!");

			return true;
		}

		case FtpCommandPass: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_PASS == FTP_COMMAND_TYPE_STRING);

			const tstr* arg = &(command->data.PROPERTY_VALUE_FOR(FTP_COMMAND_TYPE_COMMAND_PASS));

			IF_ACCOUNT_INFO_IS_OK_CONST((*state->account)) {

				if(tstr_eq_ignore_case_cstr( // NOLINT(readability-implicit-bool-conversion)
				       &(ok.username), ANON_USERNAME)) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeUserLoggedIn,
					                               "Already logged in as anon!");

					return true;
				}
			}

			// TODO(Totto): allow user changing
			IF_ACCOUNT_INFO_IS_NOT_ONLY_USER((*state->account)) {
				free_account_data(state->account);

				*state->account = new_account_info_empty();

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeBadSequence, "No user specified!");

				return true;
			}

			const tstr username = account_info_get_as_only_user(*(state->account)).username;

			const tstr* passwd = arg;

			UserValidity user_validity =
			    account_verify(argument->auth_providers, &username, passwd);

			switch(user_validity) {
				case UserValidityOk: {

					const tstr duped_username = tstr_dup(&username);

					if(tstr_is_null(&duped_username)) {
						SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError, "Internal ERROR!");

						return true;
					}

					const AccountOkData ok_data = {.permissions = AccountPermissionsReadWrite,
					                               .username = duped_username};

					free_account_data(state->account);

					*state->account = new_account_info_ok(ok_data);

					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeUserLoggedIn, "Logged In as user!");

					return true;
				}
				case UserValidityNoSuchUser: {

					free_account_data(state->account);

					*state->account = new_account_info_empty();

					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNotLoggedIn, "No such user found!");

					return true;
				}
				case UserValidityWrongPassword: {
					free_account_data(state->account);

					*state->account = new_account_info_empty();

					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNotLoggedIn, "Wrong password!");

					return true;
				}
				case UserValidityInternalError:
				default: {
					free_account_data(state->account);

					*state->account = new_account_info_empty();

					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNotLoggedIn, "Internal Error!");

					return true;
				}
			}
		}

		// permission model: everybody that is logged in can use PWD
		case FtpCommandPwd: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_PWD == FTP_COMMAND_TYPE_NONE);

			IF_ACCOUNT_INFO_IS_NOT_OK((*state->account)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNotLoggedIn,
				                               "Not logged in: can't access files!");

				return true;
			}

			char* dirname = get_current_dir_name_relative_to_ftp_root(state, true);

			if(!dirname) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError, "Internal Error!");

				return true;
			}

			SEND_RESPONSE_WITH_ERROR_CHECK_F(FtpReturnCodeDirOpSucc,
			                                 "\"%s\" is the current directory", dirname);

			free(dirname);

			return true;
		}

		// permission model: everybody that is logged in can use CWD
		case FtpCommandCwd: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_CWD == FTP_COMMAND_TYPE_STRING);

			const tstr* arg = &(command->data.PROPERTY_VALUE_FOR(FTP_COMMAND_TYPE_COMMAND_CWD));

			IF_ACCOUNT_INFO_IS_NOT_OK((*state->account)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNotLoggedIn,
				                               "Not logged in: can't access files!");

				return true;
			}

			const tstr* cwd_argument = arg;

			DirChangeResult result = change_dirname_to(state, tstr_cstr(cwd_argument));

			switch(result) {
				case DirChangeResultOk: {
					break;
				}
				case DirChangeResultErrorPathTraversal: {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTakenFatal,
					                               "Path traversal detected, aborting!");
					return true;
				}
				case DirChangeResultNoSuchDir: {

					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTakenFatal,
					                               "No such directory!");
					return true;
				}
				case DirChangeResultError:
				default: {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTakenFatal,
					                               "An unknown error occurred!");
					return true;
				}
			}

			char* dirname = get_current_dir_name_relative_to_ftp_root(state, true);

			if(!dirname) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError, "Internal Error!");

				return true;
			}

			SEND_RESPONSE_WITH_ERROR_CHECK_F(FtpReturnCodeFileActionOk,
			                                 "directory changed to \"%s\"", dirname);

			free(dirname);

			return true;
		}

		// permission model: everybody that is logged in can use CDUP
		case FtpCommandCdup: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_CDUP == FTP_COMMAND_TYPE_NONE);

			IF_ACCOUNT_INFO_IS_NOT_OK((*state->account)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNotLoggedIn,
				                               "Not logged in: can't access files!");

				return true;
			}

			const char* cdup_argument = "..";

			const DirChangeResult dir_change_result = change_dirname_to(state, cdup_argument);

			switch(dir_change_result) {
				case DirChangeResultOk: {
					break;
				}
				case DirChangeResultErrorPathTraversal: {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTakenFatal,
					                               "Path traversal detected, aborting!");
					return true;
				}
				case DirChangeResultNoSuchDir: {

					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTakenFatal,
					                               "No such directory!");
					return true;
				}
				case DirChangeResultError:
				default: {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTakenFatal,
					                               "An unknown error occurred!");
					return true;
				}
			}

			char* dirname = get_current_dir_name_relative_to_ftp_root(state, true);

			if(!dirname) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError, "Internal Error!");

				return true;
			}

			SEND_RESPONSE_WITH_ERROR_CHECK_F(FtpReturnCodeCmdOk, "directory changed to \"%s\"",
			                                 dirname);

			free(dirname);

			return true;
		}

		case FtpCommandPasv: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_PASV == FTP_COMMAND_TYPE_NONE);

			FTPPortField reserved_port =
			    get_available_port_for_passive_mode(argument->data_controller);

			if(reserved_port == 0) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeCommandNotImplemented,
				                               "Not entering passive mode. The server has no "
				                               "available ports left, try again later.");
				return true;
			}

			FTPConnectAddr data_addr = {.addr = server_addr, .port = reserved_port};

			char* port_desc = make_address_port_desc(data_addr);

			if(!port_desc) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError, "Internal Error!");

				return true;
			}

			SEND_RESPONSE_WITH_ERROR_CHECK_F(FtpReturnCodeEnteringPassiveMode,
			                                 "Entering Passive Mode %s.", port_desc);

			state->data_settings->mode = FtpDataModePassive;
			state->data_settings->addr = data_addr;

			free(port_desc);

			return true;
		}

		case FtpCommandFeat: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_FEAT == FTP_COMMAND_TYPE_NONE);

			if(state->supported_features->size == 0) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFeatureList,
				                               "No additional features supported");

				return true;
			}

			// send start
			{
				StringBuilder* string_builder = string_builder_init();

				if(!string_builder) {
					LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
					                   "Error in sending start feature response\n");
					return false;
				}

				STRING_BUILDER_APPENDF(string_builder, return false;
				                       , "%03d-Extensions supported:", FtpReturnCodeFeatureList);
				const GenericResult send_result =
				    send_string_builder_to_connection(descriptor, &string_builder);

				IF_GENERIC_RESULT_IS_ERROR_IGN(send_result) {
					LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
					                   "Error in sending start feature response\n");
					return false;
				}
			}
			for(size_t i = 0; state->supported_features->size; ++i) {
				FTPSupportedFeature feature = state->supported_features->features[i];

				StringBuilder* string_builder = string_builder_init();

				if(!string_builder) {
					LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
					                   "Error in sending manual feature response\n");
					return false;
				}

				STRING_BUILDER_APPENDF(string_builder, return false;
				                       , " " TSTR_FMT, TSTR_FMT_ARGS(feature.name));

				if(!tstr_is_null(&feature.arguments)) {
					STRING_BUILDER_APPENDF(string_builder, return false;
					                       , " " TSTR_FMT, TSTR_FMT_ARGS(feature.arguments));
				}

				const GenericResult send_result =
				    send_string_builder_to_connection(descriptor, &string_builder);

				IF_GENERIC_RESULT_IS_ERROR_CONST(send_result) {
					LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
					            "Error in sending manual feature response: " TSTR_FMT "\n",
					            TSTR_STATIC_FMT_ARGS(error.error));
					return false;
				}
			}

			SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFeatureList, "END");

			return true;
		}

		case FtpCommandPort: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_PORT == FTP_COMMAND_TYPE_PORT_INFO);

			const FTPPortInformation* port_info =
			    command->data.PROPERTY_VALUE_FOR(FTP_COMMAND_TYPE_COMMAND_PORT);

			state->data_settings->mode = FtpDataModeActive;
			state->data_settings->addr = *port_info;

			SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeCmdOk, "Entering active mode");

			return true;
		}

			// TODO(Totto): deduplicate LIST / RETR / STORand file commands
		// permission model: you have to be logged in and have WRITE Permissions
		case FtpCommandStor: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_STOR == FTP_COMMAND_TYPE_STRING);

			const tstr* arg = &(command->data.PROPERTY_VALUE_FOR(FTP_COMMAND_TYPE_COMMAND_STOR));

			IF_ACCOUNT_INFO_IS_NOT_OK((*state->account)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNotLoggedIn,
				                               "Not logged in: can't upload files!");

				return true;
			}

			/* if((state->account->data.ok_data.permissions & AccountPermissionsWrite) == 0) {
			    SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNedAcctForStore,
			                                   "No write permissions with this user!");

			    return true;
			} */

			if(state->data_settings->mode == FtpDataModeNone) {
				SEND_RESPONSE_WITH_ERROR_CHECK(
				    FtpReturnCodeFileActionNotTaken,
				    "No data conenction mode specified, specify either PASSIVE or ACTIVE");

				return true;
			}

			// NOTE: we allow overwrites, as the ftp spec says

			const tstr final_file_path = resolve_path_in_cwd(state, tstr_cstr(arg));

			if(tstr_is_null(&final_file_path)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
				                               "Path resolve error");

				return true;
			}

			struct stat stat_result;
			int result = stat(tstr_cstr(&final_file_path), &stat_result);

			if(result != 0) {
				if(errno != ENOENT) {

					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "Internal error 1");
					return true;
				}
			} else {

				bool is_folder = S_ISDIR(stat_result.st_mode);

				if(is_folder) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "Can't overwrite a folder");

					return true;
				}
			}

			// cleanup old connections, this has to happend, so that old connections for the
			// same client are free 100%, in most of the cases this is a noop
			{
				// empty the data connections and close the ones, that are no longer required or
				// timed out
				ConnectionsToClose* connections_to_close =
				    data_connections_to_close(argument->data_controller);

				for(size_t i = 0; i < TVEC_LENGTH(ConnectionDescriptorPtr, *connections_to_close);
				    ++i) {
					ConnectionDescriptor* connection_to_close =
					    TVEC_AT(ConnectionDescriptorPtr, *connections_to_close, i);
					const GenericResult _ = close_connection_descriptor(connection_to_close);
					UNUSED(_);
				}
				TVEC_FREE(ConnectionDescriptorPtr, connections_to_close);
			}

			DataConnection* data_connection = get_data_connection_for_control_thread_or_add(
			    argument->data_controller, *state->data_settings);

			if(data_connection == NULL) {

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeDataConnectionWaitingForOpen,
				                               "Ok. Waiting for data connection");

				// Wait for data connection

				Time start_time;
				bool clock_result = get_monotonic_time(&start_time);

				if(!clock_result) {
					LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
					            "time() failed: %s\n", strerror(errno));
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "Internal error 2");
					return true;
				}

				Time interval =
				    time_from_details(DATA_CONNECTION_INTERVAL_S, DATA_CONNECTION_INTERVAL_NS);

				// TODO(Totto): don't use intervals for active connection, use poll() for that!
				while(true) {

					if(g_usr1_signal_received == 0) {
						int sleep_result = ftp_specific_time_nanosleep(&interval);

						// ignore EINTR errors, as we just want to sleep, if it's shorter it's
						// not that bad, we also interrupt this thread in passive mode, so that
						// we are faster, than waiting a fixed amount
						if(sleep_result != 0 && errno != EINTR) {
							SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
							                               "Internal error 3");
							return true;
						}

						// TODO(Totto): check all 3 locations, is this correct like this?
						g_usr1_signal_received = 0;
					}

					Time current_time;
					bool clock_result_2 = get_monotonic_time(&current_time);

					if(!clock_result_2) {
						LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
						            "getting the time failed: %s\n", strerror(errno));
						SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
						                               "Internal error 4");
						return true;
					}

					double diff_time = time_diff_in_exact_seconds(current_time, start_time);

					if(diff_time >= DATA_CONNECTION_WAIT_TIMEOUT_S_D) {
						SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeDataConnectionOpenError,
						                               "Timeout on waiting for data connection");

						return true;
					}

					data_connection = get_data_connection_for_control_thread_or_add(
					    argument->data_controller, *state->data_settings);

					if(data_connection != NULL) {

						LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelTrace, LogPrintLocation),
						            "Data connection established after %f s\n", diff_time);

						break;
					}
				}
			} else {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeDataConnectionAlreadyOpen,
				                               "Ok. Sending data");

				LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelTrace, LogPrintLocation),
				                   "Data connection already established\n");
			}

			// retrieve data
			{

				ConnectionDescriptor* data_conn_descriptor =
				    data_connection_get_descriptor_to_send_to(argument->data_controller,
				                                              data_connection);

				BufferedReader* data_conn_reader = get_buffered_reader(data_conn_descriptor);

				if(data_conn_reader == NULL) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "Internal error buffered reader error");
					return true;
				}

				const BufferedReadResult resulting_data =
				    buffered_reader_get_until_end(data_conn_reader);

				if(resulting_data.type != BufferedReadResultTypeOk) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "Internal error 5");
					return true;
				}

				// store data
				bool success =
				    write_to_file(tstr_cstr(&final_file_path), resulting_data.value.buffer);

				free_buffered_reader(data_conn_reader);

				if(!success) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "Internal error 6");
					return true;
				}

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeClosingDataConnectionReqOk,
				                               "Success. Closing Data Connection");
			}

			return true;
		}

			// permission model: everybody that is logged in can use RETR
		case FtpCommandRetr: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_RETR == FTP_COMMAND_TYPE_STRING);

			const tstr* arg = &(command->data.PROPERTY_VALUE_FOR(FTP_COMMAND_TYPE_COMMAND_RETR));

			IF_ACCOUNT_INFO_IS_NOT_OK((*state->account)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNotLoggedIn,
				                               "Not logged in: can't access files!");

				return true;
			}

			if(state->data_settings->mode == FtpDataModeNone) {
				SEND_RESPONSE_WITH_ERROR_CHECK(
				    FtpReturnCodeFileActionNotTaken,
				    "No data conenction mode specified, specify either PASSIVE or ACTIVE");

				return true;
			}

			const tstr final_file_path = resolve_path_in_cwd(state, tstr_cstr(arg));

			if(tstr_is_null(&final_file_path)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
				                               "Path resolve error");

				return true;
			}

			struct stat stat_result;
			int result = stat(tstr_cstr(&final_file_path), &stat_result);

			if(result != 0) {
				if(errno == ENOENT) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "No such file / dir");

					return true;
				}

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken, "Internal error 7");

				return true;
			}

			bool is_folder = S_ISDIR(stat_result.st_mode);

			if(is_folder) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
				                               "Can't RETR a folder");

				return true;
			}

			if(access(tstr_cstr(&final_file_path), R_OK) != 0) {

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
				                               "Access to file denied");

				return true;
			}

			// cleanup old connections, this has to happend, so that old connections for the
			// same client are free 100%, in most of the cases this is a noop
			{
				// empty the data connections and close the ones, that are no longer required or
				// timed out
				ConnectionsToClose* connections_to_close =
				    data_connections_to_close(argument->data_controller);

				for(size_t i = 0; i < TVEC_LENGTH(ConnectionDescriptorPtr, *connections_to_close);
				    ++i) {
					ConnectionDescriptor* connection_to_close =
					    TVEC_AT(ConnectionDescriptorPtr, *connections_to_close, i);
					GenericResult _ = close_connection_descriptor(connection_to_close);
					UNUSED(_);
				}
				TVEC_FREE(ConnectionDescriptorPtr, connections_to_close);
			}

			DataConnection* data_connection = get_data_connection_for_control_thread_or_add(
			    argument->data_controller, *state->data_settings);

			if(data_connection == NULL) {

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeDataConnectionWaitingForOpen,
				                               "Ok. Waiting for data connection");

				// Wait for data connection

				Time start_time;
				bool clock_result = get_monotonic_time(&start_time);

				if(!clock_result) {
					LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
					            "time() failed: %s\n", strerror(errno));
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "Internal error 8");
					return true;
				}

				Time interval =
				    time_from_details(DATA_CONNECTION_INTERVAL_S, DATA_CONNECTION_INTERVAL_NS);

				// TODO(Totto): don't use intervals for active connection, use poll() for that!
				while(true) {

					if(g_usr1_signal_received == 0) {
						int sleep_result = ftp_specific_time_nanosleep(&interval);

						// ignore EINTR errors, as we just want to sleep, if it's shorter it's
						// not that bad, we also interrupt this thread in passive mode, so that
						// we are faster, than waiting a fixed amount
						if(sleep_result != 0 && errno != EINTR) {
							SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
							                               "Internal error 9");
							return true;
						}

						g_usr1_signal_received = 0;
					}

					Time current_time;
					bool clock_result_2 = get_monotonic_time(&current_time);

					if(!clock_result_2) {
						LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
						            "getting the time failed: %s\n", strerror(errno));
						SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
						                               "Internal error 10");
						return true;
					}

					double diff_time = time_diff_in_exact_seconds(current_time, start_time);

					if(diff_time >= DATA_CONNECTION_WAIT_TIMEOUT_S_D) {
						SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeDataConnectionOpenError,
						                               "Timeout on waiting for data connection");

						return true;
					}

					data_connection = get_data_connection_for_control_thread_or_add(
					    argument->data_controller, *state->data_settings);

					if(data_connection != NULL) {

						LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelTrace, LogPrintLocation),
						            "Data connection established after %f s\n", diff_time);

						break;
					}
				}
			} else {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeDataConnectionAlreadyOpen,
				                               "Ok. Sending data");

				LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelTrace, LogPrintLocation),
				                   "Data connection already established\n");
			}

			// send data
			{

				ConnectionDescriptor* data_conn_descriptor =
				    data_connection_get_descriptor_to_send_to(argument->data_controller,
				                                              data_connection);

				if(descriptor == NULL) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
					                               "Internal error: 11");
					return true;
				}

				SendMode send_mode = get_current_send_mode(state);

				if(send_mode == SendModeUnsupported) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
					                               "Unsupported send mode");
					return true;
				}

				SendData* data_to_send = get_data_to_send_for_retr(tstr_cstr(&final_file_path));

				if(data_to_send == NULL) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
					                               "Internal error 12");
					return true;
				}

				// this is used, so that we can check in between single sends (e.g. in a list),
				// if the user send us a ABORT COMMAND
				SendProgress* send_progress = setup_send_progress(data_to_send, send_mode);

				while(!send_progress_is_finished(send_progress)) {

					if(!send_data_to_send(data_to_send, data_conn_descriptor, send_mode,
					                      send_progress)) {
						free_send_data(data_to_send);

						SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
						                               "Internal send error");
						return true;
					}
				}

				free_send_data(data_to_send);
				free_send_progress(send_progress);

				if(!data_connection_close(argument->data_controller, data_connection)) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
					                               "Internal error 13");
					return true;
				}

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeClosingDataConnectionReqOk,
				                               "Success. Closing Data Connection");
			}

			return true;
		}

#define FREE_AT_END() \
	do { \
	} while(false)

		// permission model: everybody that is logged in can use LIST
		case FtpCommandList: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_LIST == FTP_COMMAND_TYPE_OPT_STRING);

			const OptionalString arg =
			    command->data.PROPERTY_VALUE_FOR(FTP_COMMAND_TYPE_COMMAND_LIST);

			IF_ACCOUNT_INFO_IS_NOT_OK((*state->account)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeNotLoggedIn,
				                               "Not logged in: can't access files!");

				FREE_AT_END();
				return true;
			}

			if(state->data_settings->mode == FtpDataModeNone) {
				SEND_RESPONSE_WITH_ERROR_CHECK(
				    FtpReturnCodeFileActionNotTaken,
				    "No data conenction mode specified, specify either PASSIVE or ACTIVE");

				FREE_AT_END();
				return true;
			}

			tstr actual_arg = tstr_null();

			IF_OPTIONAL_STRING_IS_VALUE_CONST(arg) {
				actual_arg = value.value;
			}
			else {
				// A null argument implies the user's current working or default directory.
				actual_arg = TSTR_LIT(".");
			}

			tstr final_file_path = resolve_path_in_cwd(state, tstr_cstr(&actual_arg));

			if(tstr_is_null(&final_file_path)) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
				                               "Path resolve error");

				return true;
			}

#undef FREE_AT_END
#define FREE_AT_END() \
	do { \
		tstr_free(&final_file_path); \
	} while(false)

			struct stat stat_result;
			int stat_ret = stat(tstr_cstr(&final_file_path), &stat_result);

			if(stat_ret != 0) {
				FREE_AT_END();

				if(errno == ENOENT) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "No such file / dir");

					return true;
				}

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
				                               "Internal error 14");

				return true;
			}

			bool is_folder = S_ISDIR(stat_result.st_mode);

			if(access(tstr_cstr(&final_file_path), R_OK) != 0) {
				const char* file_type_str =
				    is_folder ? "folder" : "file"; // NOLINT(readability-implicit-bool-conversion)

				SEND_RESPONSE_WITH_ERROR_CHECK_F(FtpReturnCodeFileActionNotTaken,
				                                 "Access to %s denied", file_type_str);

				FREE_AT_END();
				return true;
			}

			// cleanup old connections, this has to happend, so that old connections for the
			// same client are free 100%, in most of the cases this is a noop
			{
				// empty the data connections and close the ones, that are no longer required or
				// timed out
				ConnectionsToClose* connections_to_close =
				    data_connections_to_close(argument->data_controller);

				for(size_t i = 0; i < TVEC_LENGTH(ConnectionDescriptorPtr, *connections_to_close);
				    ++i) {
					ConnectionDescriptor* connection_to_close =
					    TVEC_AT(ConnectionDescriptorPtr, *connections_to_close, i);
					GenericResult _ = close_connection_descriptor(connection_to_close);
					UNUSED(_);
				}
				TVEC_FREE(ConnectionDescriptorPtr, connections_to_close);
			}

			DataConnection* data_connection = get_data_connection_for_control_thread_or_add(
			    argument->data_controller, *state->data_settings);

			if(data_connection == NULL) {

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeDataConnectionWaitingForOpen,
				                               "Ok. Waiting for data connection");

				// Wait for data connection

				Time start_time;
				bool clock_result = get_monotonic_time(&start_time);

				if(!clock_result) {
					LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
					            "time() failed: %s\n", strerror(errno));
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
					                               "Internal error 15");

					FREE_AT_END();
					return true;
				}

				Time interval =
				    time_from_details(DATA_CONNECTION_INTERVAL_S, DATA_CONNECTION_INTERVAL_NS);

				// TODO(Totto): don't use intervals for active connection, use poll() for that!
				while(true) {

					if(g_usr1_signal_received == 0) {
						int sleep_result = ftp_specific_time_nanosleep(&interval);

						// ignore EINTR errors, as we just want to sleep, if it's shorter it's
						// not that bad, we also interrupt this thread in passive mode, so that
						// we are faster, than waiting a fixed amount
						if(sleep_result != 0 && errno != EINTR) {
							SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
							                               "Internal error 16");

							FREE_AT_END();
							return true;
						}

						g_usr1_signal_received = 0;
					}

					Time current_time;
					bool clock_result_2 = get_monotonic_time(&current_time);

					if(!clock_result_2) {
						LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
						            "getting the time failed: %s\n", strerror(errno));
						SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionNotTaken,
						                               "Internal  17");

						FREE_AT_END();
						return true;
					}

					double diff_time = time_diff_in_exact_seconds(current_time, start_time);

					if(diff_time >= DATA_CONNECTION_WAIT_TIMEOUT_S_D) {
						SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeDataConnectionOpenError,
						                               "Timeout on waiting for data connection");

						FREE_AT_END();
						return true;
					}

					data_connection = get_data_connection_for_control_thread_or_add(
					    argument->data_controller, *state->data_settings);

					if(data_connection != NULL) {

						LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelTrace, LogPrintLocation),
						            "Data connection established after %f s\n", diff_time);

						break;
					}
				}
			} else {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeDataConnectionAlreadyOpen,
				                               "Ok. Sending data");

				LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelTrace, LogPrintLocation),
				                   "Data connection already established\n");
			}

			// send data
			{

				ConnectionDescriptor* data_conn_descriptor =
				    data_connection_get_descriptor_to_send_to(argument->data_controller,
				                                              data_connection);

				if(descriptor == NULL) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
					                               "Internal error 17");

					FREE_AT_END();
					return true;
				}

				SendMode send_mode = get_current_send_mode(state);

				if(send_mode == SendModeUnsupported) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
					                               "Unsupported send mode");

					FREE_AT_END();
					return true;
				}

				SendData* data_to_send = get_data_to_send_for_list(
				    is_folder, tstr_cstr(&final_file_path), state->options->send_format);

				if(data_to_send == NULL) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
					                               "Internal error 18");

					FREE_AT_END();
					return true;
				}

				// this is used, so that we can check in between single sends (e.g. in a list),
				// if the user send us a ABORT COMMAND
				SendProgress* send_progress = setup_send_progress(data_to_send, send_mode);

				while(!send_progress_is_finished(send_progress)) {
					if(!send_data_to_send(data_to_send, data_conn_descriptor, send_mode,
					                      send_progress)) {
						free_send_data(data_to_send);

						SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
						                               "Internal send error");

						FREE_AT_END();
						return true;
					}
				}

				free_send_data(data_to_send);
				free_send_progress(send_progress);

				if(!data_connection_close(argument->data_controller, data_connection)) {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeFileActionAborted,
					                               "Internal error 19");

					FREE_AT_END();
					return true;
				}

				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeClosingDataConnectionReqOk,
				                               "Success. Closing Data Connection");
			}

			FREE_AT_END();
			return true;
		}

#undef FREE_AT_END

		case FtpCommandType: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_TYPE == FTP_COMMAND_TYPE_TYPE_INFO);

			const FtpCommandTypeInformation* type_info =
			    command->data.PROPERTY_VALUE_FOR(FTP_COMMAND_TYPE_COMMAND_TYPE);

			IF_FTP_COMMAND_TYPE_INFORMATION_IS_OTHER_IGN(*type_info) {
				SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeCommandNotImplementedForParam,
				                               "Not Implemented!");
				return true;
			}

			const FtpTransmissionType normal_data =
			    ftp_command_type_information_get_as_normal_const_ref(type_info)->type;

			switch(normal_data & FtpTransmissionTypeMaskBase) {
				case FtpTransmissionTypeAscii: {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError,
					                               "ASCII type not supported atm!");

					return false;
					// state->current_type = FtpTransmissionTypeAscii;
					// break;
				}
				case FtpTransmissionTypeEbcdic: {
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError,
					                               "EBCDIC type not supported atm!");

					return false;
					// state->current_type = FtpTransmissionTypeEbcdic;
					// break;
				}
				case FtpTransmissionTypeImage: {
					state->current_type = FtpTransmissionTypeImage;
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeCmdOk, "Set Type To Binary!");
					return true;
				}
				default:
					SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSyntaxError, "Internal ERROR!");

					return true;
			}

			// TODO(Totto): also handle flags
			SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeCmdOk, "Set Type!");

			return true;
		}

		case FtpCommandAuth: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_AUTH == FTP_COMMAND_TYPE_STRING);

#ifdef _SIMPLE_SERVER_SECURE_DISABLED
			SEND_RESPONSE_WITH_ERROR_CHECK(
			    FtpReturnCodeCommandNotImplemented,
			    "AUTH not supported, server not build with ssl / tls enabled!");
			return true;
#else

			SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeCommandNotImplemented,
			                               "AUTH recognized, but command not implemented!");

			return true;

#endif
		}

		case FtpCommandSyst: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_SYST == FTP_COMMAND_TYPE_NONE);

			// see e.g: https://cr.yp.to/ftp/syst.html
			SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeSystemName, "UNIX Type: L8 Version: Linux");

			return true;
		}

		case FtpCommandNoop: {
			static_assert(FTP_COMMAND_TYPE_COMMAND_NOOP == FTP_COMMAND_TYPE_NONE);

			SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeCmdOk, "");

			return true;
		}

		default: {
			LOG_MESSAGE(LogLevelWarn, "Command %s not implemented\n", get_command_name(command));
			SEND_RESPONSE_WITH_ERROR_CHECK(FtpReturnCodeCommandNotImplemented,
			                               "Command not implemented!");

			return true;
		}
	}
}

static volatile sig_atomic_t
    g_signal_received = // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
    0;

// only setting the volatile sig_atomic_t g_signal_received' in here
static void receive_signal(int signal_number) {
	g_signal_received = signal_number;
}

// this is the function, that runs in the listener, it receives all necessary information
// trough the argument
NODISCARD static ListenerError
ftp_control_listener_thread_function_impl(FTPControlThreadArgument* argument) {

	set_thread_name("control listener thread");

	LOG_MESSAGE_SIMPLE(LogLevelTrace, "Starting control listener thread\n");

#define POLL_FD_AMOUNT 2

	struct pollfd poll_fds[POLL_FD_AMOUNT] = {};
	// initializing the structs for poll
	poll_fds[0].fd = argument->socket_fd;
	poll_fds[0].events = POLLIN;

	int sig_fd = get_signal_like_fd(SIGINT);
	// TODO(Totto): don't exit here
	CHECK_FOR_ERROR(sig_fd, "While trying to cancel the listener Thread on signal",
	                exit(ExitCodeFailure););

	poll_fds[1].fd = sig_fd;
	poll_fds[1].events = POLLIN;
	// loop and accept incoming requests
	while(true) {

		// TODO(Totto): Set cancel state in correct places!

		// the function poll makes the heavy lifting, the timeout 5000 is completely
		// arbitrary and should not be to short, but otherwise it doesn't matter that much,
		// since it aborts on POLLIN from the socket_fd or the signalFd
		int status = 0;
		while(status == 0) {
			status = poll(poll_fds, POLL_FD_AMOUNT,
			              5000); // NOLINT(readability-magic-numbers)
			if(status < 0) {
				LOG_MESSAGE(LogLevelError, "poll failed: %s\n", strerror(errno));
				continue;
			}
		}

		if(poll_fds[1].revents == POLLIN || g_signal_received != 0) {
			// TODO(Totto): This fd isn't closed, when pthread_cancel is called from somewhere
			// else, fix that somehow
			close(poll_fds[1].fd);
			int result = pthread_cancel(pthread_self());
			CHECK_FOR_ERROR(result, "While trying to cancel the listener Thread on signal",
			                return ListenerErrorThreadCancel;);

			return ListenerErrorThreadAfterCancel;
		}

		// the poll didn't see a POLLIN event in the argument.socket_fd fd, so the accept
		// will fail, just redo the poll
		if(poll_fds[0].revents != POLLIN) {
			continue;
		}

		struct sockaddr_in client_addr;
		socklen_t addr_len = sizeof(client_addr);

		// would be better to set cancel state in the right places!!
		const NativeFd connection_fd =
		    accept(argument->socket_fd, (struct sockaddr*)&client_addr, &addr_len);
		CHECK_FOR_ERROR(connection_fd, "While Trying to accept a socket",
		                return ListenerErrorAccept;);

		if(addr_len != sizeof(client_addr)) {
			LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
			                   "Accept has wrong addr_len\n");
			return ListenerErrorAccept;
		}

		FTPControlConnectionArgument* connection_argument =
		    TRTTI_ALLOC(FTPControlConnectionArgument);

		if(!connection_argument) {
			LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelWarn, LogPrintLocation),
			                   "Couldn't allocate memory!\n");
			return ListenerErrorMalloc;
		}

		FTPState* connection_ftp_state = alloc_default_state(argument->global_folder);

		if(!connection_ftp_state) {
			LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelWarn, LogPrintLocation),
			                   "Couldn't allocate memory!\n");
			TRTTI_DESTROY(FTPControlConnectionArgument, connection_argument);
			return ListenerErrorMalloc;
		}

		// to have longer lifetime, that is needed here, since otherwise it would be "dead"
		connection_argument->contexts = argument->contexts;
		connection_argument->listener_thread = pthread_self();
		connection_argument->connection_fd = connection_fd;
		connection_argument->state = connection_ftp_state;
		connection_argument->addr = client_addr;
		connection_argument->data_controller = argument->data_controller;
		connection_argument->data_orchestrator = argument->data_orchestrator;
		connection_argument->auth_providers = argument->auth_providers;

		// push to the queue, but not await, since when we wait it wouldn't be fast and
		// ready to accept new connections
		const GenericResult push_res =
		    tqueue_push(argument->job_id_queue,
		                pool_submit(argument->pool, ftp_control_socket_connection_handler,
		                            connection_argument));

		IF_GENERIC_RESULT_IS_ERROR_IGN(push_res) {
			return ListenerErrorQueuePush;
		}

		// not waiting directly, but when the queue grows to fast, it is reduced, then the
		// listener thread MIGHT block, but probably are these first jobs already finished,
		// so its super fast,but if not doing that, the queue would overflow, nothing in
		// here is a cancellation point, so it's safe to cancel here, since only accept then
		// really cancels
		// TODO(Totto): can I access this size, or is it a race condition?
		const size_t size = argument->job_id_queue->size;
		if(size > FTP_MAX_QUEUE_SIZE) {
			const size_t boundary = size / 2;
			size_t remaining_size = size;
			while(remaining_size > boundary) {

				JobId* job_id = (JobId*)tqueue_pop(argument->job_id_queue);

				ANY_TYPE(JobError) result = pool_await(job_id);

				if(is_job_error(result)) {
					if((JobError)result != JobErrorNone) {
						print_job_error((JobError)result);
					}
				} else if(result == PTHREAD_CANCELED) {
					LOG_MESSAGE_SIMPLE(LogLevelError, "A connection thread was cancelled!\n");
				} else {
					LOG_MESSAGE(LogLevelError,
					            "A connection thread was terminated with wrong error: %p!\n",
					            result);
				}

				--remaining_size;
			}
		}

		// gets cancelled in accept, there it also is the most time!
		// otherwise if it would cancel other functions it would be baaaad, but only accept
		// is here a cancel point!
	}
}

ANY_TYPE(ListenerError)
ftp_control_listener_thread_function(TRTTI_PTR(FTPControlThreadArgument*) arg) {
	FTPControlThreadArgument* const argument =
	    TRTTI_ANNOTATED_PTR_CAST(FTPControlThreadArgument, arg);

	ListenerError result = ftp_control_listener_thread_function_impl(argument);

	TRTTI_DESTROY(FTPControlThreadArgument, argument);

	return ANY_RETURN(result);
}

#define POLL_INTERVALL 5000

NODISCARD static ListenerError
ftp_data_listener_thread_function_impl(FTPDataThreadArgument* const argument) {

	set_thread_name("data listener thread");

	bool success = data_connection_set_port_as_available(argument->data_controller,
	                                                     argument->port_index, argument->port);

	if(!success) {
		LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
		                   "Failed to set port as available\n");
		return ListenerErrorDataController;
	}

#define POLL_FD_AMOUNT 2

#define POLL_SOCKET_ARR_INDEX 0
#define POLL_SIG_ARR_INDEX 1

	struct pollfd poll_fds[POLL_FD_AMOUNT] = {};
	// initializing the structs for poll
	poll_fds[POLL_SOCKET_ARR_INDEX].fd = argument->fd;
	poll_fds[POLL_SOCKET_ARR_INDEX].events = POLLIN;

	int sig_fd = get_signal_like_fd(SIGINT);
	// TODO(Totto): don't exit here
	CHECK_FOR_ERROR(sig_fd, "While trying to cancel a data listener Thread on signal",
	                exit(ExitCodeFailure););

	poll_fds[POLL_SIG_ARR_INDEX].fd = sig_fd;
	poll_fds[POLL_SIG_ARR_INDEX].events = POLLIN;
	// loop and accept incoming requests
	while(true) {

		// TODO(Totto): Set cancel state in correct places!

		// the function poll makes the heavy lifting, the timeout 5000 is completely
		// arbitrary and should not be to short, but otherwise it doesn't matter that much,
		// since it aborts on POLLIN from the socket_fd or the signalFd
		int status = 0;
		while(status == 0) {
			status = poll(poll_fds, POLL_FD_AMOUNT, POLL_INTERVALL);
			if(status < 0) {
				LOG_MESSAGE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation), "poll failed: %s\n",
				            strerror(errno));
				continue;
			}
		}

		if(poll_fds[POLL_SIG_ARR_INDEX].revents == POLLIN || g_signal_received != 0) {

			// TODO(Totto): This fd (sigset fd) isn't closed, when pthread_cancel is called from
			// somewhere else, fix that somehow
			close(poll_fds[POLL_SIG_ARR_INDEX].fd);
			int result = pthread_cancel(pthread_self());
			CHECK_FOR_ERROR(result, "While trying to cancel a data listener Thread on signal",
			                return ListenerErrorThreadCancel;);

			return ListenerErrorThreadAfterCancel;
		}

		// the poll didn't see a POLLIN event in the argument.socket_fd fd, so the accept
		// will fail, just redo the poll
		if(poll_fds[POLL_SOCKET_ARR_INDEX].revents != POLLIN) {

			// do that here, so that it is done every now and then

			{
				// empty the data connections and close the ones, that are no longer required or
				// timed out
				ConnectionsToClose* connections_to_close =
				    data_connections_to_close(argument->data_controller);

				for(size_t i = 0; i < TVEC_LENGTH(ConnectionDescriptorPtr, *connections_to_close);
				    ++i) {
					ConnectionDescriptor* connection_to_close =
					    TVEC_AT(ConnectionDescriptorPtr, *connections_to_close, i);
					GenericResult _ = close_connection_descriptor(connection_to_close);
					UNUSED(_);
				}
				TVEC_FREE(ConnectionDescriptorPtr, connections_to_close);
			}

			continue;
		}

		struct sockaddr_in client_addr;
		socklen_t addr_len = sizeof(client_addr);

		// would be better to set cancel state in the right places!!
		int connection_fd = accept(argument->fd, (struct sockaddr*)&client_addr, &addr_len);
		CHECK_FOR_ERROR(connection_fd, "While Trying to accept a socket",
		                return ListenerErrorAccept;);

		if(addr_len != sizeof(client_addr)) {
			LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
			                   "Accept has wrong addr_len\n");
			return ListenerErrorAccept;
		}

		LOG_MESSAGE_SIMPLE(LogLevelInfo, "Got a new passive data connection\n");

		DataConnection* data_connection = get_data_connection_for_data_thread_or_add_passive(
		    argument->data_controller, argument->port_index);

		if(data_connection == NULL) {
			LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
			                   "get_data_connection_for_data_thread_or_add_passive failed\n");
			return ListenerErrorDataController;
		}

		// TODO(Totto): get correct context, in future if we use tls
		// TODO(Totto): should we also support tls here? Answer, there is a separate FTP rfc
		// extension to set the encryption state of the data connection, per default it is off

		const SecureOptions* const options =
		    initialize_secure_options(false, tstr_static_null(), tstr_static_null());

		ConnectionContext* context = get_connection_context(options);

		ConnectionDescriptor* const descriptor = get_connection_descriptor(context, connection_fd);

		bool add_success =
		    data_controller_add_descriptor(argument->data_controller, data_connection, descriptor);

		if(!add_success) {
			LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
			                   "data_controller_add_descriptor failed\n");
			return ListenerErrorDataController;
		}

		// clean up old ones
		{
			// empty the data connections and close the ones, that are no longer required or
			// timed out
			ConnectionsToClose* connections_to_close =
			    data_connections_to_close(argument->data_controller);

			for(size_t i = 0; i < TVEC_LENGTH(ConnectionDescriptorPtr, *connections_to_close);
			    ++i) {
				ConnectionDescriptor* connection_to_close =
				    TVEC_AT(ConnectionDescriptorPtr, *connections_to_close, i);
				const GenericResult _ = close_connection_descriptor(connection_to_close);
				UNUSED(_);
			}
			TVEC_FREE(ConnectionDescriptorPtr, connections_to_close);
		}
	}

	return ListenerErrorNone;
}

ANY_TYPE(ListenerError) ftp_data_listener_thread_function(TRTTI_PTR(FTPDataThreadArgument*) arg) {
	FTPDataThreadArgument* const argument = TRTTI_ANNOTATED_PTR_CAST(FTPDataThreadArgument, arg);

	ListenerError result = ftp_data_listener_thread_function_impl(argument);

	TRTTI_DESTROY(FTPDataThreadArgument, argument);

	return ANY_RETURN(result);
}

NODISCARD static ListenerError
ftp_data_orchestrator_thread_function_impl(FTPDataOrchestratorArgument* argument) {

	set_thread_name("data orchestrator thread");

	LOG_MESSAGE_SIMPLE(LogLevelTrace, "Starting data orchestrator thread\n");

	FTPPassivePortStatus* local_port_status_arr =
	    (FTPPassivePortStatus*)malloc(sizeof(FTPPassivePortStatus) * argument->port_amount);

	if(local_port_status_arr == NULL) {
		LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelError, LogPrintLocation),
		                   "Failed to setup passive port array\n");
		return ListenerErrorDataController;
	}

	for(size_t i = 0; i < argument->port_amount; ++i) {
		FTPPortField port = argument->ports[i];

		local_port_status_arr[i].port = port;
		local_port_status_arr[i].success = false;

		int sock_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		CHECK_FOR_ERROR(sock_fd, "While Trying to create a port listening socket",
		                goto cont_outer;);

		// set the reuse port option to the socket, so it can be reused
		const int optval = 1;
		int option_return1 = setsockopt(sock_fd, SOL_SOCKET, SO_REUSEPORT, &optval, sizeof(optval));
		CHECK_FOR_ERROR(option_return1,
		                "While Trying to set a port listening socket option 'SO_REUSEPORT'",
		                goto cont_outer;);

		struct sockaddr_in addr = ZERO_STRUCT(struct sockaddr_in);

		addr.sin_family = AF_INET;
		// hto functions are used for networking, since there every number is BIG ENDIAN and
		// linux has Little Endian
		addr.sin_port = htons(port);
		// INADDR_ANY is 0.0.0.0, which means every port, but when nobody forwards it,
		// it means, that by default only localhost can be used to access it
		addr.sin_addr.s_addr = htonl(INADDR_ANY);

		int result1 = bind(sock_fd, (struct sockaddr*)&addr, sizeof(addr));
		CHECK_FOR_ERROR(result1, "While trying to bind a port listening socket to port",
		                goto cont_outer;);

		result1 = listen(sock_fd, FTP_SOCKET_BACKLOG_SIZE);
		CHECK_FOR_ERROR(result1, "While trying to listen on a port listening socket",
		                goto cont_outer;);

		FTPDataThreadArgument* data_thread_argument = TRTTI_ALLOC(FTPDataThreadArgument);

		if(data_thread_argument == NULL) {
			free(local_port_status_arr);
			return ListenerErrorGeneric;
		}

		*data_thread_argument = (FTPDataThreadArgument){
		    .data_controller = argument->data_controller,
		    .port = port,
		    .port_index = i,
		    .fd = sock_fd,
		};

		// creating the data thread
		int result2 = pthread_create(&local_port_status_arr[i].thread_ref, NULL,
		                             ftp_data_listener_thread_function, data_thread_argument);
		CHECK_FOR_THREAD_ERROR(result2,
		                       "An Error occurred while trying to create a port listening Thread",
		                       goto cont_outer;);

		// a simple trick to label for loops and continue in it
	cont_outer:
		continue;
	}

	bool has_error = false;

	// launched every thread, now wait for them
	for(size_t i = 0; i < argument->port_amount; ++i) {
		FTPPassivePortStatus port_status = local_port_status_arr[i];

		ANY_TYPE(ListenerError) return_value = ANY_RETURN(ListenerErrorNone);
		int result = pthread_join(port_status.thread_ref, &return_value);
		CHECK_FOR_THREAD_ERROR(result,
		                       "An Error occurred while trying to wait for a port listening Thread",
		                       has_error = true;
		                       goto cont_outer2;);

		if(is_listener_error(return_value)) {
			if((ListenerError)return_value != ListenerErrorNone) {
				print_listener_error((ListenerError)return_value);
			}
		} else if(return_value != PTHREAD_CANCELED) {
			LOG_MESSAGE_SIMPLE(LogLevelError,
			                   "A port listener thread wasn't cancelled properly!\n");
		} else if(return_value == PTHREAD_CANCELED) {
			LOG_MESSAGE_SIMPLE(LogLevelInfo, "A port listener thread was cancelled properly!\n");
		} else {
			LOG_MESSAGE(LogLevelError,
			            "A port listener thread was terminated with wrong error: %p!\n",
			            return_value);
		}

	cont_outer2:
		continue;
	}

	free(local_port_status_arr);
	return has_error ? ListenerErrorThreadCancel // NOLINT(readability-implicit-bool-conversion)
	                 : ListenerErrorNone;
}

ANY_TYPE(ListenerError)
ftp_data_orchestrator_thread_function(TRTTI_PTR(FTPDataOrchestratorArgument*) arg) {
	FTPDataOrchestratorArgument* const argument =
	    TRTTI_ANNOTATED_PTR_CAST(FTPDataOrchestratorArgument, arg);

	ListenerError result = ftp_data_orchestrator_thread_function_impl(argument);

	TRTTI_DESTROY(FTPDataOrchestratorArgument, argument);

	return ANY_RETURN(result);
}

ExitCode start_ftp_server(const FTPPortField control_port, tstr folder,
                          SecureOptions* const options,
                          AuthenticationProviders* const auth_providers) {

	// using TCP  and not 0, which is more explicit about what protocol to use
	// so essentially a socket is created, the protocol is AF_INET alias the IPv4 Prototol,
	// the socket type is SOCK_STREAM, meaning it has reliable read and write capabilities,
	// all other types are not that well suited for that example
	int control_socket_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	CHECK_FOR_ERROR(control_socket_fd, "While Trying to create control socket",
	                return ExitCodeFailure;);

	// set the reuse port option to the socket, so it can be reused
	const int optval = 1;
	int option_return1 =
	    setsockopt(control_socket_fd, SOL_SOCKET, SO_REUSEPORT, &optval, sizeof(optval));
	CHECK_FOR_ERROR(option_return1, "While Trying to set the control socket option 'SO_REUSEPORT'",
	                return ExitCodeFailure;);

	// creating the sockaddr_in struct, each number that is used in context of network has
	// to be converted into network byte order (Big Endian, linux uses Little Endian) that
	// is relevant for each multibyte value, essentially everything but char, so htons is
	// used, where x stands for different lengths of numbers, s for int, l for long
	struct sockaddr_in control_addr = ZERO_STRUCT(struct sockaddr_in);

	control_addr.sin_family = AF_INET;
	// hto functions are used for networking, since there every number is BIG ENDIAN and
	// linux has Little Endian
	control_addr.sin_port = htons(control_port);
	// INADDR_ANY is 0.0.0.0, which means every port, but when nobody forwards it,
	// it means, that by default only localhost can be used to access it
	control_addr.sin_addr.s_addr = htonl(INADDR_ANY);

	// since bind is generic, the specific struct has to be casted, and the actual length
	// has to be given, this is a function signature, just to satisfy the typings, the real
	// requirements are given in the responsive protocol man page, here ip(7) also note that
	// ports below 1024 are  privileged ports, meaning, that you require special permissions
	// to be able to bind to them ( CAP_NET_BIND_SERVICE capability) (the simple way of
	// getting that is being root, or executing as root: sudo ...)
	int result1 = bind(control_socket_fd, (struct sockaddr*)&control_addr, sizeof(control_addr));
	CHECK_FOR_ERROR(result1, "While trying to bind control socket to port",
	                return ExitCodeFailure;);

	// FTP_SOCKET_BACKLOG_SIZE is used, to be able to change it easily, here it denotes the
	// connections that can be unaccepted in the queue, to be accepted, after that is full,
	// the protocol discards these requests listen starts listening on that socket, meaning
	// new connections can be accepted
	result1 = listen(control_socket_fd, FTP_SOCKET_BACKLOG_SIZE);
	CHECK_FOR_ERROR(result1, "While trying to listen on control socket", return ExitCodeFailure;);

	LOG_MESSAGE(LogLevelInfo, "To use this simple FTP Server visit ftp://localhost:%d'.\n",
	            control_port);

	// set up the signal handler
	// just create a sigaction structure, then add the handler
	struct sigaction action = {};

	action.sa_handler = receive_signal;
	// initialize the mask to be empty
	int empty_set_result = sigemptyset(&action.sa_mask);
	sigaddset(&action.sa_mask, SIGINT);
	int result_act = sigaction(SIGINT, &action, NULL);
	if(result_act < 0 || empty_set_result < 0) {
		LOG_MESSAGE(LogLevelError, "Couldn't set signal interception: %s\n", strerror(errno));
		return ExitCodeFailure;
	}

	// create pool and queue! then initializing both!
	// the pool is created and destroyed outside of the listener, so the listener can be
	// cancelled and then the main thread destroys everything accordingly
	ThreadPool control_pool;
	const CreateResult create_result1 = pool_create(&control_pool, 0);
	if(create_result1.error != CreateErrorNone) {
		print_create_error(create_result1.error);
		return ExitCodeFailure;
	}

	// this is a internal synchronized queue! tqueue_init creates a semaphore that handles
	// that
	TQueue control_job_id_queue;

	const GenericResult queue_init_res = tqueue_init(&control_job_id_queue);

	IF_GENERIC_RESULT_IS_ERROR_IGN(queue_init_res) {
		return ExitCodeFailure;
	};

	// this is an array of pointers
	ConnectionContextPtrs control_contexts = TVEC_EMPTY(ConnectionContextPtr);

	const TvecResult allocate_result = TVEC_ALLOCATE_UNINITIALIZED(
	    ConnectionContextPtr, &control_contexts, control_pool.worker_threads_amount);

	if(allocate_result != TvecResultOk) { // NOLINT(readability-implicit-bool-conversion)
		LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelWarn, LogPrintLocation),
		                   "Couldn't allocate memory!\n");
		return ExitCodeFailure;
	}

	// TODO(Totto): implement implicit TLS
	const SecureOptions* const final_options =
	    is_secure(options) // NOLINT(readability-implicit-bool-conversion)
	        ? initialize_secure_options(false, tstr_static_null(), tstr_static_null())
	        : options;

	for(size_t i = 0; i < control_pool.worker_threads_amount; ++i) {
		ConnectionContext* context = get_connection_context(final_options);

		const TvecResult push_res =
		    TVEC_SET_AT(ConnectionContextPtr, &control_contexts, i, context);

		if(push_res != TvecResultOk) { // NOLINT(readability-implicit-bool-conversion)
			TVEC_FREE(ConnectionContextPtr, &control_contexts);
			return ExitCodeFailure;
		}
	}

	size_t port_amount = DEFAULT_PASSIVE_PORT_AMOUNT;

	DataController* data_controller = initialize_data_controller(port_amount);

	if(!data_controller) {
		LOG_MESSAGE_SIMPLE(COMBINE_LOG_FLAGS(LogLevelWarn, LogPrintLocation),
		                   "Couldn't allocate memory!\n");

		for(size_t i = 0; i < control_pool.worker_threads_amount; ++i) {
			free_connection_context(TVEC_AT(ConnectionContextPtr, control_contexts, i));
		}
		TVEC_FREE(ConnectionContextPtr, &control_contexts);
		return ExitCodeFailure;
	}

	FTPPortField* ports = (FTPPortField*)malloc(port_amount * sizeof(FTPPortField));

	for(uint32_t i = 0; i < port_amount; ++i) {
		uint32_t next_port = ((uint32_t)control_port) + 1 + i;
		if(next_port > UINT16_MAX) {
			next_port = control_port - (next_port - UINT16_MAX);
		}
		ports[i] = (uint16_t)next_port;
	}

	// initializing the thread Arguments for the single listener thread, it receives all
	// necessary arguments
	pthread_t data_orchestrator_thread = {};

	FTPDataOrchestratorArgument* data_thread_argument = TRTTI_ALLOC(FTPDataOrchestratorArgument);

	if(data_thread_argument == NULL) {
		return ExitCodeFailure;
	}

	*data_thread_argument = (FTPDataOrchestratorArgument){
	    .data_controller = data_controller, .port_amount = port_amount, .ports = ports};

	// creating the data thread
	int result2 = pthread_create(&data_orchestrator_thread, NULL,
	                             ftp_data_orchestrator_thread_function, data_thread_argument);
	CHECK_FOR_THREAD_ERROR(result2,
	                       "An Error occurred while trying to create a new data listener Thread",
	                       return ExitCodeFailure;);

	pthread_t control_listener_thread = {};
	FTPControlThreadArgument* control_thread_argument = TRTTI_ALLOC(FTPControlThreadArgument);

	if(control_thread_argument == NULL) {
		return ExitCodeFailure;
	}

	*control_thread_argument = (FTPControlThreadArgument){
	    .pool = &control_pool,
	    .job_id_queue = &control_job_id_queue,
	    .contexts = control_contexts,
	    .socket_fd = control_socket_fd,
	    .global_folder = folder,
	    .data_controller = data_controller,
	    .data_orchestrator = data_orchestrator_thread,
	    .auth_providers = auth_providers,
	};

	// creating the control thread
	result1 = pthread_create(&control_listener_thread, NULL, ftp_control_listener_thread_function,
	                         control_thread_argument);
	CHECK_FOR_THREAD_ERROR(result1,
	                       "An Error occurred while trying to create a new control listener Thread",
	                       return ExitCodeFailure;);

	// wait for the single listener thread to finish, that happens when he is cancelled via
	// shutdown request
	ANY_TYPE(ListenerError) control_return_value = ANY_RETURN(ListenerErrorNone);
	result1 = pthread_join(control_listener_thread, &control_return_value);
	CHECK_FOR_THREAD_ERROR(result1, "An Error occurred while trying to wait for a control Thread",
	                       return ExitCodeFailure;);

	if(is_listener_error(control_return_value)) {
		if((ListenerError)control_return_value != ListenerErrorNone) {
			print_listener_error((ListenerError)control_return_value);
		}
	} else if(control_return_value != PTHREAD_CANCELED) {
		LOG_MESSAGE_SIMPLE(LogLevelError,
		                   "The control listener thread wasn't cancelled properly!\n");
	} else if(control_return_value == PTHREAD_CANCELED) {
		LOG_MESSAGE_SIMPLE(LogLevelInfo, "The control listener thread was cancelled properly!\n");
	} else {
		LOG_MESSAGE(LogLevelError,
		            "The control listener thread was terminated with wrong error: %p!\n",
		            control_return_value);
	}

	ANY_TYPE(ListenerError) data_return_value = ANY_RETURN(ListenerErrorNone);
	result2 = pthread_join(data_orchestrator_thread, &data_return_value);
	CHECK_FOR_THREAD_ERROR(result2, "An Error occurred while trying to wait for a data Thread",
	                       return ExitCodeFailure;);

	if(is_listener_error(data_return_value)) {
		if((ListenerError)data_return_value != ListenerErrorNone) {
			print_listener_error((ListenerError)data_return_value);
		}
	} else if(data_return_value != PTHREAD_CANCELED) {
		LOG_MESSAGE_SIMPLE(LogLevelError,
		                   "The ftp data listener thread wasn't cancelled properly!\n");
	} else if(data_return_value == PTHREAD_CANCELED) {
		LOG_MESSAGE_SIMPLE(LogLevelInfo, "The ftp data listener thread was cancelled properly!\n");
	} else {
		LOG_MESSAGE(LogLevelError,
		            "The ftp data listener thread was terminated with wrong error: %p!\n",
		            data_return_value);
	}

	// since the listener doesn't wait on the jobs, the main thread has to do that work!
	// the queue can be filled, which can lead to a problem!!
	while(!tqueue_is_empty(&control_job_id_queue)) {
		JobId* job_id = (JobId*)tqueue_pop(&control_job_id_queue);

		ANY_TYPE(JobError) result = pool_await(job_id);

		if(is_job_error(result)) {
			if((JobError)result != JobErrorNone) {
				print_job_error((JobError)result);
			}
		} else if(result == PTHREAD_CANCELED) {
			LOG_MESSAGE_SIMPLE(LogLevelError, "A connection thread was cancelled!\n");
		} else {
			LOG_MESSAGE(LogLevelError, "A connection thread was terminated with wrong error: %p!\n",
			            result);
		}
	}

	// then after all were awaited the pool is destroyed
	const GenericResult destroy_result1 = pool_destroy(&control_pool);

	IF_GENERIC_RESULT_IS_ERROR_IGN(destroy_result1) {
		return ExitCodeFailure;
	}

	// then the queue is destroyed
	const GenericResult destroy_result2 = tqueue_destroy(&control_job_id_queue);

	IF_GENERIC_RESULT_IS_ERROR_IGN(destroy_result2) {
		return ExitCodeFailure;
	}

	// finally closing the whole socket, so that the port is useable by other programs or by
	// this again, NOTES: ip(7) states :" A TCP local socket address that has been bound is
	// unavailable for  some time after closing, unless the SO_REUSEADDR flag has been set.
	// Care should be taken when using this flag as it makes TCP less reliable." So
	// essentially saying, also correctly closed sockets aren't available after a certain
	// time, even if closed correctly!
	result1 = close(control_socket_fd);
	CHECK_FOR_ERROR(result1, "While trying to close the control socket", return ExitCodeFailure;);

	free(ports);

	for(size_t i = 0; i < control_pool.worker_threads_amount; ++i) {
		free_connection_context(TVEC_AT(ConnectionContextPtr, control_contexts, i));
	}

	tstr_free(&folder);

	free_authentication_providers(auth_providers);

#ifdef _SIMPLE_SERVER_USE_OPENSSL
	openssl_cleanup_global_state();
#endif

	return ExitCodeSuccess;
}
