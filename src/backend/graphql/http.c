/*-------------------------------------------------------------------------
 *
 * http.c
 *	  Native GraphQL HTTP ingress worker.
 *
 * Portions Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "access/xact.h"
#include "commands/async.h"
#include "catalog/namespace.h"
#include "common/base64.h"
#include "common/cryptohash.h"
#include "common/hmac.h"
#include "common/ip.h"
#include "graphql/executor.h"
#include "graphql/graphql.h"
#include "graphql/plan.h"
#include "graphql/parser.h"
#include "lib/stringinfo.h"
#include "libpq/libpq.h"
#include "libpq/pqsignal.h"
#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "postmaster/interrupt.h"
#include "postmaster/postmaster.h"
#include "port.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/proc.h"
#include "tcop/tcopprot.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/jsonb.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/timeout.h"
#include "utils/wait_event.h"

#define GRAPHQL_HTTP_PATH "/graphql"
#define GRAPHQL_HTTP_ALT_PATH "/postgres/graphql"
#define GRAPHQL_HTTP_MAX_LISTEN 8
#define GRAPHQL_HTTP_MAX_REQUEST_BYTES (1024 * 1024)
#define GRAPHQL_HTTP_IO_WAIT_MS 1000
#define GRAPHQL_HTTP_REQUEST_TIMEOUT_MS 30000
#define GRAPHQL_HTTP_WS_PATH "/graphql/ws"
#define GRAPHQL_HTTP_WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
#define GRAPHQL_HTTP_WS_MAX_FRAME_BYTES (1024 * 1024)

typedef struct GraphQLWebsocketMessage
{
	char	   *type;
	char	   *id;
	char	   *payload_json;
} GraphQLWebsocketMessage;

static uint32 GraphQLHTTPWaitEvent = 0;
static List *GraphQLHTTPActiveNotifyChannels = NIL;
static bool GraphQLHTTPSubscriptionWake = false;

void		GraphQLHTTPMain(Datum main_arg);
pg_noreturn void GraphQLHTTPBackendMain(void);
static void graphql_http_handle_client(pgsocket client_sock);
static bool graphql_http_read_request(pgsocket client_sock,
									  StringInfo connection_buffer,
									  StringInfo request);
static bool graphql_http_wait_socket(pgsocket sock, int wake_events, long timeout_ms);
static bool graphql_http_extract_request(const char *request,
										 char **path,
										 char **query,
										 char **operation_name,
										 char **variables_json,
										 char **role_name,
										 char **auth_header,
										 char **error_message);
static bool graphql_http_extract_json_string(const char *body,
											 const char *key,
											 char **value);
static bool graphql_http_extract_json_value(const char *body,
											const char *key,
											char **value);
static char *graphql_http_json_unescape(const char *start, int len);
static char *graphql_http_find_header(const char *headers, const char *name);
static bool graphql_http_authenticate(const char *auth_header,
									  const char *requested_role,
									  char **effective_role_name,
									  char **claims_json,
									  int *status_code,
									  char **error_message);
static bool graphql_http_parse_jwt(const char *auth_header,
								   char **header_json,
								   char **payload_json,
								   char **signature_b64,
								   char **signed_data,
								   char **error_message);
static bool graphql_http_verify_jwt_hs256(const char *header_json,
										  const char *payload_json,
										  const char *signature_b64,
										  const char *signed_data,
										  char **error_message);
static bool graphql_http_try_admin_password(const char *auth_header,
											const char *requested_role,
											char **effective_role_name,
											int *status_code,
											char **error_message);
static char *graphql_http_base64url_decode(const char *value, int *out_len,
										   char **error_message);
static bool graphql_http_jsonb_get_top_level_value(Jsonb *jsonb,
												   const char *key,
												   JsonbValue *result);
static bool graphql_http_jsonb_get_top_level_string(Jsonb *jsonb,
													const char *key,
													char **value);
static bool graphql_http_jsonb_claim_is_valid_now(Jsonb *jsonb,
												  const char *claim_name,
												  bool upper_bound,
												  char **error_message);
static bool graphql_http_apply_claim_settings(Jsonb *claims, char **error_message);
static char *graphql_http_sanitize_claim_name(const char *name);
static bool graphql_http_execute(const char *query,
								 const char *operation_name,
								 const char *variables_json,
								 const char *role_name,
								 const char *claims_json,
								 char **payload,
								 int *status_code,
								 char **error_message);
static bool graphql_http_detect_operation_type(const char *query_text,
											   const char *operation_name,
											   GraphQLOperationType *operation_type,
											   char **error_message);
static char *graphql_http_build_success(Jsonb *data);
static char *graphql_http_build_error(const char *message);
static char *graphql_http_escape_json(const char *value);
static bool graphql_http_request_wants_close(const char *request);
static void graphql_http_send_response(pgsocket client_sock,
									   int status_code,
									   const char *body,
									   bool close_connection);
static bool graphql_http_send_all(pgsocket sock, const char *buf, size_t len);
static void graphql_http_finish_client(pgsocket client_sock);
static const char *graphql_http_status_text(int status_code);
static bool graphql_http_keepalive_allowed(int requests_served,
										   const char **close_reason);
static bool graphql_http_is_websocket_upgrade(const char *request,
											 char **path,
											 char **role_name,
											 char **auth_header,
											 char **error_message);
static bool graphql_http_handle_websocket(pgsocket client_sock,
										  const char *request,
										  const char *role_name,
										  const char *auth_header,
										  char **error_message);
static char *graphql_http_build_websocket_accept(const char *sec_key);
static bool graphql_http_send_websocket_upgrade(pgsocket client_sock,
												const char *sec_accept,
												const char *protocol);
static bool graphql_http_websocket_send_text(pgsocket client_sock,
											 const char *payload);
static bool graphql_http_websocket_send_json_message(pgsocket client_sock,
													 const char *type,
													 const char *id,
													 const char *payload_json);
static bool graphql_http_websocket_send_pong(pgsocket client_sock,
											 const char *payload,
											 int payload_len);
static bool graphql_http_websocket_send_close(pgsocket client_sock,
											  uint16 code,
											  const char *reason);
static bool graphql_http_websocket_read_frame(pgsocket client_sock,
											  int *opcode,
											  char **payload,
											  int *payload_len,
											  bool *closed,
											  char **error_message);
static bool graphql_http_read_exact(pgsocket sock, char *buf, size_t len);
static bool graphql_http_parse_websocket_message(const char *payload,
												 GraphQLWebsocketMessage *message,
												 char **error_message);
static void graphql_http_collect_subscription_relids(const GraphQLPlanNode *node,
													 Bitmapset **relids);
static List *graphql_http_subscription_channels(const char *query,
												const char *operation_name,
												Oid roleid,
												char **error_message);
static bool graphql_http_listen_channels(List *channels, char **error_message);
static void graphql_http_unlisten_all_channels(void);
static bool graphql_http_notify_deliver_hook(const char *channel,
											 const char *payload,
											 int32 srcPid);
static bool graphql_http_websocket_fail_subscription(pgsocket client_sock,
													 const char *id,
													 const char *message);

void
GraphQLHTTPBackendMain(void)
{
	MemoryContext oldcontext;
	int			cancel_key_len;

	Assert(MyClientSocket != NULL);

	ReserveExternalFD();
	oldcontext = MemoryContextSwitchTo(TopMemoryContext);
	MyProcPort = pq_init(MyClientSocket);
	MemoryContextSwitchTo(oldcontext);
	whereToSendOutput = DestRemote;

	pqsignal(SIGHUP, SignalHandlerForConfigReload);
	pqsignal(SIGINT, StatementCancelHandler);
	pqsignal(SIGTERM, die);
	if (IsUnderPostmaster)
		pqsignal(SIGQUIT, quickdie);
	else
		pqsignal(SIGQUIT, die);
	InitializeTimeouts();
	pqsignal(SIGPIPE, SIG_IGN);
	pqsignal(SIGUSR1, procsignal_sigusr1_handler);
	pqsignal(SIGUSR2, SIG_IGN);
	pqsignal(SIGFPE, FloatExceptionHandler);
	pqsignal(SIGCHLD, SIG_DFL);

	InitProcess();
	BaseInit();
	sigprocmask(SIG_SETMASK, &UnBlockSig, NULL);

	cancel_key_len = (MyProcPort == NULL || MyProcPort->proto >= PG_PROTOCOL(3, 2)) ?
		MAX_CANCEL_KEY_LENGTH : 4;
	if (!pg_strong_random(&MyCancelKey, cancel_key_len))
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("could not generate random cancel key for GraphQL HTTP backend")));
	MyCancelKeyLength = cancel_key_len;

	MemoryContextSwitchTo(TopMemoryContext);
	InitPostgres(GraphQLHTTPDatabase, InvalidOid, NULL, InvalidOid,
				 INIT_PG_SKIP_CLIENT_AUTH,
				 NULL);
	if (PostmasterContext)
	{
		MemoryContextDelete(PostmasterContext);
		PostmasterContext = NULL;
	}
	if (IsInitProcessingMode())
		SetProcessingMode(NormalProcessing);

	GraphQLHTTPWaitEvent = WaitEventExtensionNew("GraphQLHttpIo");
	graphql_http_handle_client(MyProcPort->sock);
	MyProcPort->sock = PGINVALID_SOCKET;
	proc_exit(0);
}

void
GraphQLHTTPRegister(void)
{
	/* GraphQL HTTP now reuses ordinary backend children via postmaster accept. */
}

void
GraphQLHTTPMain(Datum main_arg)
{
	(void) main_arg;
	ereport(FATAL,
			(errmsg("GraphQL HTTP background workers are no longer used; requests now run in ordinary backend children")));
}

static void
graphql_http_handle_client(pgsocket client_sock)
{
	MemoryContext connection_context;
	MemoryContext oldcontext;
	StringInfoData connection_buffer;
	TimestampTz	connection_started_at;
	int			requests_served = 0;
	const char *close_reason = "client_close";

	connection_context = AllocSetContextCreate(TopMemoryContext,
											   "GraphQLHttpConnectionContext",
											   ALLOCSET_DEFAULT_SIZES);
	oldcontext = MemoryContextSwitchTo(connection_context);
	initStringInfo(&connection_buffer);
	MemoryContextSwitchTo(oldcontext);
	connection_started_at = GetCurrentTimestamp();

	for (;;)
	{
		MemoryContext request_context;
		MemoryContext request_oldcontext;
		StringInfoData request;
		char	   *path = NULL;
		char	   *query = NULL;
		char	   *operation_name = NULL;
		char	   *variables_json = NULL;
		char	   *role_name = NULL;
		char	   *auth_header = NULL;
		char	   *payload = NULL;
		char	   *error_message = NULL;
		int			status_code = 0;
		bool		close_connection = true;
		GraphQLOperationType operation_type = GRAPHQL_OP_QUERY;

		CHECK_FOR_INTERRUPTS();
		request_context = AllocSetContextCreate(TopMemoryContext,
												"GraphQLHttpRequestContext",
												ALLOCSET_DEFAULT_SIZES);
		request_oldcontext = MemoryContextSwitchTo(request_context);

		initStringInfo(&request);
		if (!graphql_http_read_request(client_sock, &connection_buffer, &request))
		{
			if (request.len == 0)
			{
				close_reason = "client_eof";
				MemoryContextSwitchTo(request_oldcontext);
				MemoryContextDelete(request_context);
				break;
			}

			close_reason = "bad_request";
			graphql_http_send_response(client_sock, 400,
									   "{\"errors\":[{\"message\":\"invalid or oversized HTTP request\"}]}",
									   true);
			MemoryContextSwitchTo(request_oldcontext);
			MemoryContextDelete(request_context);
			break;
		}

		close_connection = graphql_http_request_wants_close(request.data);
		if (graphql_http_is_websocket_upgrade(request.data, &path, &role_name,
											  &auth_header,
											  &error_message))
		{
			if (!graphql_http_handle_websocket(client_sock, request.data, role_name,
											   auth_header,
											   &error_message) &&
				error_message != NULL)
			{
				close_reason = "websocket_error";
				payload = graphql_http_build_error(error_message);
				graphql_http_send_response(client_sock, 400, payload, true);
			}
			MemoryContextSwitchTo(request_oldcontext);
			MemoryContextDelete(request_context);
			MemoryContextDelete(connection_context);
			return;
		}

		if (!graphql_http_extract_request(request.data, &path, &query,
										  &operation_name, &variables_json, &role_name,
										  &auth_header,
										  &error_message))
		{
			close_reason = "bad_request";
			payload = graphql_http_build_error(error_message);
			graphql_http_send_response(client_sock, 400, payload, true);
			MemoryContextSwitchTo(request_oldcontext);
			MemoryContextDelete(request_context);
			break;
		}
		if (strcmp(path, GRAPHQL_HTTP_PATH) != 0 &&
			strcmp(path, GRAPHQL_HTTP_ALT_PATH) != 0)
		{
			close_reason = "not_found";
			graphql_http_send_response(client_sock, 404,
									   "{\"errors\":[{\"message\":\"unknown GraphQL path\"}]}",
									   close_connection);
			MemoryContextSwitchTo(request_oldcontext);
			MemoryContextDelete(request_context);
			if (close_connection)
				break;
			continue;
		}

		if (!graphql_http_detect_operation_type(query, operation_name,
												 &operation_type, &error_message))
		{
			if (!close_connection && !graphql_http_keepalive_allowed(requests_served + 1,
																  &close_reason))
				close_connection = true;
			payload = graphql_http_build_error(error_message);
			graphql_http_send_response(client_sock, 400, payload, close_connection);
			MemoryContextSwitchTo(request_oldcontext);
			MemoryContextDelete(request_context);
			requests_served++;
			if (close_connection)
				break;
			continue;
		}
		if (operation_type == GRAPHQL_OP_SUBSCRIPTION)
		{
			if (!close_connection && !graphql_http_keepalive_allowed(requests_served + 1,
																  &close_reason))
				close_connection = true;
			payload = graphql_http_build_error("subscription operations require WebSocket transport on /graphql/ws");
			graphql_http_send_response(client_sock, 400, payload, close_connection);
			MemoryContextSwitchTo(request_oldcontext);
			MemoryContextDelete(request_context);
			requests_served++;
			if (close_connection)
				break;
			continue;
		}

		if (!graphql_http_execute(query, operation_name, variables_json, role_name,
								  auth_header,
								  &payload, &status_code, &error_message))
		{
			if (!close_connection && !graphql_http_keepalive_allowed(requests_served + 1,
																  &close_reason))
				close_connection = true;
			payload = graphql_http_build_error(error_message);
			graphql_http_send_response(client_sock, status_code, payload,
									   close_connection);
			MemoryContextSwitchTo(request_oldcontext);
			MemoryContextDelete(request_context);
			requests_served++;
			if (close_connection)
				break;
			continue;
		}

		if (!close_connection && !graphql_http_keepalive_allowed(requests_served + 1,
															  &close_reason))
			close_connection = true;
		graphql_http_send_response(client_sock, status_code, payload,
								   close_connection);
		MemoryContextSwitchTo(request_oldcontext);
		MemoryContextDelete(request_context);
		requests_served++;
		if (close_connection)
			break;
	}

	if (GraphQLHTTPLogConnections)
		elog(LOG, "GraphQL HTTP connection served %d request(s) in %ld ms (%s)",
			 requests_served,
			 TimestampDifferenceMilliseconds(connection_started_at,
											GetCurrentTimestamp()),
			 close_reason);
	MemoryContextDelete(connection_context);
	graphql_http_finish_client(client_sock);
}

static bool
graphql_http_read_request(pgsocket client_sock,
						  StringInfo connection_buffer,
						  StringInfo request)
{
	char		buf[8192];
	ssize_t		nread;
	long		waited_ms = 0;
	long		timeout_ms;

	for (;;)
	{
		char	   *headers_end;
		char	   *content_length_value = NULL;
		long		content_length = 0;
		long		header_bytes;
		long		total_bytes;

		headers_end = strstr(connection_buffer->data, "\r\n\r\n");
		if (headers_end != NULL)
		{
			header_bytes = (headers_end + 4) - connection_buffer->data;
			content_length_value = graphql_http_find_header(connection_buffer->data,
															"Content-Length");
			if (content_length_value != NULL)
				content_length = strtol(content_length_value, NULL, 10);

			if (content_length < 0 ||
				content_length > GRAPHQL_HTTP_MAX_REQUEST_BYTES)
				return false;

			total_bytes = header_bytes + content_length;
			if (connection_buffer->len >= total_bytes)
			{
				appendBinaryStringInfo(request, connection_buffer->data, total_bytes);
				if (connection_buffer->len > total_bytes)
					memmove(connection_buffer->data,
							connection_buffer->data + total_bytes,
							connection_buffer->len - total_bytes);
				connection_buffer->len -= total_bytes;
				connection_buffer->data[connection_buffer->len] = '\0';
				return true;
			}
		}

		timeout_ms = (connection_buffer->len == 0 &&
					  GraphQLHTTPKeepAliveTimeoutMs > 0) ?
			GraphQLHTTPKeepAliveTimeoutMs : GRAPHQL_HTTP_REQUEST_TIMEOUT_MS;
		if (!graphql_http_wait_socket(client_sock, WL_SOCKET_READABLE,
									  GRAPHQL_HTTP_IO_WAIT_MS))
		{
			waited_ms += GRAPHQL_HTTP_IO_WAIT_MS;
			if (waited_ms > timeout_ms)
				return false;
			continue;
		}

		nread = recv(client_sock, buf, sizeof(buf), 0);
		if (nread <= 0)
			return false;

		appendBinaryStringInfo(connection_buffer, buf, nread);
		if (connection_buffer->len > GRAPHQL_HTTP_MAX_REQUEST_BYTES)
			return false;
	}
}

static bool
graphql_http_keepalive_allowed(int requests_served, const char **close_reason)
{
	int			nfree = 0;

	if (GraphQLHTTPMaxKeepAliveRequests > 0 &&
		requests_served >= GraphQLHTTPMaxKeepAliveRequests)
	{
		if (close_reason != NULL)
			*close_reason = "keepalive_max_requests";
		return false;
	}
	if (GraphQLHTTPMinFreeProcs > 0 &&
		!HaveNFreeProcs(GraphQLHTTPMinFreeProcs, &nfree))
	{
		if (close_reason != NULL)
			*close_reason = "connection_pressure";
		return false;
	}
	if (close_reason != NULL)
		*close_reason = "client_keepalive";
	return true;
}

static bool
graphql_http_wait_socket(pgsocket sock, int wake_events, long timeout_ms)
{
	int			rc;

	for (;;)
	{
		rc = WaitLatchOrSocket(MyLatch,
							   WL_LATCH_SET | WL_EXIT_ON_PM_DEATH |
							   WL_TIMEOUT | wake_events,
							   sock,
							   timeout_ms,
							   GraphQLHTTPWaitEvent);
		if (rc & WL_LATCH_SET)
		{
			ResetLatch(MyLatch);
			CHECK_FOR_INTERRUPTS();
			continue;
		}
		if (rc & wake_events)
			return true;
		return false;
	}
}

static bool
graphql_http_extract_request(const char *request,
							 char **path,
							 char **query,
							 char **operation_name,
							 char **variables_json,
							 char **role_name,
							 char **auth_header,
							 char **error_message)
{
	const char *line_end;
	const char *path_start;
	const char *path_end;
	const char *body;
	char	   *content_type;

	line_end = strstr(request, "\r\n");
	if (line_end == NULL)
	{
		*error_message = pstrdup("malformed HTTP request line");
		return false;
	}
	if (strncmp(request, "POST ", 5) != 0)
	{
		*error_message = pstrdup("only HTTP POST is supported");
		return false;
	}

	path_start = request + 5;
	path_end = strchr(path_start, ' ');
	if (path_end == NULL || path_end >= line_end)
	{
		*error_message = pstrdup("malformed HTTP request path");
		return false;
	}
	*path = pnstrdup(path_start, path_end - path_start);

	body = strstr(request, "\r\n\r\n");
	if (body == NULL)
	{
		*error_message = pstrdup("missing HTTP request body");
		return false;
	}
	body += 4;

	content_type = graphql_http_find_header(request, "Content-Type");
	if (content_type != NULL &&
		pg_strncasecmp(content_type, "application/graphql", 19) == 0)
		*query = pstrdup(body);
	else if (!graphql_http_extract_json_string(body, "query", query))
	{
		*error_message = pstrdup("request body must include a GraphQL query");
		return false;
	}

	(void) graphql_http_extract_json_string(body, "operationName", operation_name);
	(void) graphql_http_extract_json_value(body, "variables", variables_json);

	*role_name = graphql_http_find_header(request, "X-GraphQL-Role");
	if (*role_name == NULL)
		(void) graphql_http_extract_json_string(body, "role", role_name);
	*auth_header = graphql_http_find_header(request, "Authorization");

	return true;
}

static bool
graphql_http_extract_json_string(const char *body,
								 const char *key,
								 char **value)
{
	char	   *pattern;
	const char *match;
	const char *cursor;
	const char *start;
	const char *end;
	bool		escaped = false;

	pattern = psprintf("\"%s\"", key);
	match = strstr(body, pattern);
	pfree(pattern);
	if (match == NULL)
		return false;

	cursor = strchr(match, ':');
	if (cursor == NULL)
		return false;
	cursor++;
	while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' || *cursor == '\r')
		cursor++;
	if (*cursor != '"')
		return false;

	start = ++cursor;
	while (*cursor != '\0')
	{
		if (!escaped && *cursor == '"')
		{
			end = cursor;
			*value = graphql_http_json_unescape(start, end - start);
			return true;
		}
		if (*cursor == '\\' && !escaped)
			escaped = true;
		else
			escaped = false;
		cursor++;
	}

	return false;
}

static bool
graphql_http_extract_json_value(const char *body,
								const char *key,
								char **value)
{
	char	   *pattern;
	const char *match;
	const char *cursor;
	const char *start;
	int			depth = 0;
	bool		in_string = false;
	bool		escaped = false;

	pattern = psprintf("\"%s\"", key);
	match = strstr(body, pattern);
	pfree(pattern);
	if (match == NULL)
		return false;

	cursor = strchr(match, ':');
	if (cursor == NULL)
		return false;
	cursor++;
	while (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' || *cursor == '\r')
		cursor++;
	if (*cursor != '{' && *cursor != '[' && pg_strncasecmp(cursor, "null", 4) != 0)
		return false;
	if (pg_strncasecmp(cursor, "null", 4) == 0)
		return false;

	start = cursor;
	while (*cursor != '\0')
	{
		char ch = *cursor;

		if (in_string)
		{
			if (!escaped && ch == '"')
				in_string = false;
			escaped = (!escaped && ch == '\\');
			cursor++;
			continue;
		}

		if (ch == '"')
			in_string = true;
		else if (ch == '{' || ch == '[')
			depth++;
		else if (ch == '}' || ch == ']')
		{
			depth--;
			if (depth == 0)
			{
				cursor++;
				*value = pnstrdup(start, cursor - start);
				return true;
			}
		}

		cursor++;
	}

	return false;
}

static char *
graphql_http_json_unescape(const char *start, int len)
{
	StringInfoData buf;
	int			i;

	initStringInfo(&buf);
	for (i = 0; i < len; i++)
	{
		char		ch = start[i];

		if (ch != '\\')
		{
			appendStringInfoChar(&buf, ch);
			continue;
		}

		i++;
		if (i >= len)
			break;

		switch (start[i])
		{
			case '"':
			case '\\':
			case '/':
				appendStringInfoChar(&buf, start[i]);
				break;
			case 'b':
				appendStringInfoChar(&buf, '\b');
				break;
			case 'f':
				appendStringInfoChar(&buf, '\f');
				break;
			case 'n':
				appendStringInfoChar(&buf, '\n');
				break;
			case 'r':
				appendStringInfoChar(&buf, '\r');
				break;
			case 't':
				appendStringInfoChar(&buf, '\t');
				break;
			default:
				appendStringInfoChar(&buf, start[i]);
				break;
		}
	}

	return buf.data;
}

static char *
graphql_http_find_header(const char *headers, const char *name)
{
	const char *line = headers;
	size_t		name_len = strlen(name);

	while (line != NULL && *line != '\0')
	{
		const char *line_end = strstr(line, "\r\n");
		const char *value;

		if (line_end == NULL)
			line_end = line + strlen(line);
		if (line_end == line)
			break;

		if (pg_strncasecmp(line, name, name_len) == 0 &&
			line[name_len] == ':')
		{
			value = line + name_len + 1;
			while (*value == ' ' || *value == '\t')
				value++;
			return pnstrdup(value, line_end - value);
		}

		line = strstr(line, "\r\n");
		if (line != NULL)
			line += 2;
	}

	return NULL;
}

static char *
graphql_http_base64url_decode(const char *value, int *out_len, char **error_message)
{
	int			input_len;
	int			padded_len;
	char	   *padded;
	char	   *decoded;
	int			decoded_len;
	int			i;

	if (value == NULL)
		return NULL;

	input_len = strlen(value);
	padded_len = input_len;
	while ((padded_len % 4) != 0)
		padded_len++;

	padded = palloc(padded_len + 1);
	for (i = 0; i < input_len; i++)
	{
		if (value[i] == '-')
			padded[i] = '+';
		else if (value[i] == '_')
			padded[i] = '/';
		else
			padded[i] = value[i];
	}
	while (i < padded_len)
		padded[i++] = '=';
	padded[padded_len] = '\0';

	decoded = palloc(pg_b64_dec_len(padded_len) + 1);
	decoded_len = pg_b64_decode(padded, padded_len, (uint8 *) decoded,
								pg_b64_dec_len(padded_len));
	pfree(padded);
	if (decoded_len < 0)
	{
		if (error_message != NULL)
			*error_message = pstrdup("invalid JWT base64url encoding");
		pfree(decoded);
		return NULL;
	}
	decoded[decoded_len] = '\0';
	if (out_len != NULL)
		*out_len = decoded_len;
	return decoded;
}

static bool
graphql_http_jsonb_get_top_level_value(Jsonb *jsonb, const char *key, JsonbValue *result)
{
	JsonbIterator *it;
	JsonbValue	v;
	int			r;
	bool		expect_value = false;

	if (jsonb == NULL || !JB_ROOT_IS_OBJECT(jsonb))
		return false;

	it = JsonbIteratorInit(&jsonb->root);
	while ((r = JsonbIteratorNext(&it, &v, false)) != WJB_DONE)
	{
		if (r == WJB_KEY)
		{
			expect_value = (v.type == jbvString &&
							strncmp(v.val.string.val, key, v.val.string.len) == 0 &&
							key[v.val.string.len] == '\0');
			continue;
		}
		if (expect_value && (r == WJB_VALUE || r == WJB_ELEM ||
							 r == WJB_BEGIN_OBJECT || r == WJB_BEGIN_ARRAY))
		{
			*result = v;
			return true;
		}
		expect_value = false;
	}

	return false;
}

static bool
graphql_http_jsonb_get_top_level_string(Jsonb *jsonb, const char *key, char **value)
{
	JsonbValue	v;

	if (!graphql_http_jsonb_get_top_level_value(jsonb, key, &v))
		return false;
	if (v.type != jbvString)
		return false;

	*value = pnstrdup(v.val.string.val, v.val.string.len);
	return true;
}

static bool
graphql_http_jsonb_claim_is_valid_now(Jsonb *jsonb,
									  const char *claim_name,
									  bool upper_bound,
									  char **error_message)
{
	JsonbValue	v;
	int64		claim_value = 0;
	time_t		now = time(NULL);

	if (!graphql_http_jsonb_get_top_level_value(jsonb, claim_name, &v))
		return true;

	if (v.type == jbvNumeric)
		claim_value = DatumGetInt64(DirectFunctionCall1(numeric_int8,
														NumericGetDatum(v.val.numeric)));
	else if (v.type == jbvString)
		claim_value = strtoll(pnstrdup(v.val.string.val, v.val.string.len), NULL, 10);
	else
	{
		if (error_message != NULL)
			*error_message = psprintf("JWT claim \"%s\" must be numeric", claim_name);
		return false;
	}

	if (upper_bound)
	{
		if ((int64) now > claim_value)
		{
			if (error_message != NULL)
				*error_message = psprintf("JWT claim \"%s\" has expired", claim_name);
			return false;
		}
	}
	else
	{
		if ((int64) now < claim_value)
		{
			if (error_message != NULL)
				*error_message = psprintf("JWT claim \"%s\" is not valid yet", claim_name);
			return false;
		}
	}

	return true;
}

static char *
graphql_http_sanitize_claim_name(const char *name)
{
	StringInfoData buf;
	const char *ptr;

	initStringInfo(&buf);
	for (ptr = name; *ptr != '\0'; ptr++)
	{
		if (isalnum((unsigned char) *ptr) || *ptr == '_')
			appendStringInfoChar(&buf, pg_tolower((unsigned char) *ptr));
		else
			appendStringInfoChar(&buf, '_');
	}
	return buf.data;
}

static bool
graphql_http_apply_claim_settings(Jsonb *claims, char **error_message)
{
	JsonbIterator *it;
	JsonbValue	v;
	int			r;
	char	   *pending_key = NULL;

	if (claims == NULL)
		return true;
	if (!JB_ROOT_IS_OBJECT(claims))
	{
		if (error_message != NULL)
			*error_message = pstrdup("JWT payload must be a JSON object");
		return false;
	}

	it = JsonbIteratorInit(&claims->root);
	while ((r = JsonbIteratorNext(&it, &v, false)) != WJB_DONE)
	{
		if (r == WJB_KEY)
		{
			pending_key = pnstrdup(v.val.string.val, v.val.string.len);
			continue;
		}

		if (pending_key != NULL && r == WJB_VALUE)
		{
			char	   *setting_name;
			char	   *sanitized;
			char	   *value_text = NULL;

			if (v.type == jbvString)
				value_text = pnstrdup(v.val.string.val, v.val.string.len);
			else if (v.type == jbvBool)
				value_text = pstrdup(v.val.boolean ? "true" : "false");
			else if (v.type == jbvNumeric)
				value_text = DatumGetCString(DirectFunctionCall1(numeric_out,
																 NumericGetDatum(v.val.numeric)));
			else if (v.type == jbvNull)
				value_text = pstrdup("");
			else
			{
				Jsonb	   *jb = JsonbValueToJsonb(&v);

				value_text = DatumGetCString(DirectFunctionCall1(jsonb_out,
																 JsonbPGetDatum(jb)));
			}

			sanitized = graphql_http_sanitize_claim_name(pending_key);
			setting_name = psprintf("%s.%s",
									(GraphQLJWTClaimsPrefix && *GraphQLJWTClaimsPrefix)
									? GraphQLJWTClaimsPrefix
									: "jwt.claim",
									sanitized);
			(void) set_config_option(setting_name,
									 value_text,
									 PGC_SUSET,
									 PGC_S_SESSION,
									 GUC_ACTION_LOCAL,
									 true,
									 0,
									 false);
			pfree(sanitized);
			pfree(setting_name);
			pending_key = NULL;
		}
	}

	return true;
}

static bool
graphql_http_parse_jwt(const char *auth_header,
					   char **header_json,
					   char **payload_json,
					   char **signature_b64,
					   char **signed_data,
					   char **error_message)
{
	const char *token;
	const char *dot1;
	const char *dot2;
	char	   *header_b64;
	char	   *payload_b64;

	if (auth_header == NULL || *auth_header == '\0')
	{
		if (error_message != NULL)
			*error_message = pstrdup("missing Authorization header");
		return false;
	}
	if (pg_strncasecmp(auth_header, "Bearer ", 7) != 0)
	{
		if (error_message != NULL)
			*error_message = pstrdup("Authorization header must use Bearer token");
		return false;
	}

	token = auth_header + 7;
	dot1 = strchr(token, '.');
	if (dot1 == NULL)
	{
		if (error_message != NULL)
			*error_message = pstrdup("malformed JWT");
		return false;
	}
	dot2 = strchr(dot1 + 1, '.');
	if (dot2 == NULL)
	{
		if (error_message != NULL)
			*error_message = pstrdup("malformed JWT");
		return false;
	}

	header_b64 = pnstrdup(token, dot1 - token);
	payload_b64 = pnstrdup(dot1 + 1, dot2 - dot1 - 1);
	*signature_b64 = pstrdup(dot2 + 1);
	*signed_data = pnstrdup(token, dot2 - token);
	*header_json = graphql_http_base64url_decode(header_b64, NULL, error_message);
	*payload_json = graphql_http_base64url_decode(payload_b64, NULL, error_message);
	pfree(header_b64);
	pfree(payload_b64);
	return (*header_json != NULL && *payload_json != NULL);
}

static bool
graphql_http_verify_jwt_hs256(const char *header_json,
							  const char *payload_json,
							  const char *signature_b64,
							  const char *signed_data,
							  char **error_message)
{
	Jsonb	   *header_jsonb;
	Jsonb	   *payload_jsonb;
	char	   *alg = NULL;
	pg_hmac_ctx *hmac = NULL;
	uint8		signature[32];
	char	   *encoded = NULL;
	int			encoded_len;
	int			i;
	unsigned char mismatch = 0;

	if (GraphQLJWTSecret == NULL || *GraphQLJWTSecret == '\0')
	{
		if (error_message != NULL)
			*error_message = pstrdup("graphql.jwt_secret must be configured when JWT auth is enabled");
		return false;
	}

	header_jsonb = DatumGetJsonbP(DirectFunctionCall1(jsonb_in,
													 CStringGetDatum(header_json)));
	payload_jsonb = DatumGetJsonbP(DirectFunctionCall1(jsonb_in,
													  CStringGetDatum(payload_json)));

	if (!graphql_http_jsonb_get_top_level_string(header_jsonb, "alg", &alg) ||
		strcmp(alg, "HS256") != 0)
	{
		if (error_message != NULL)
			*error_message = pstrdup("JWT alg must be HS256");
		return false;
	}

	hmac = pg_hmac_create(PG_SHA256);
	if (hmac == NULL ||
		pg_hmac_init(hmac, (const uint8 *) GraphQLJWTSecret, strlen(GraphQLJWTSecret)) < 0 ||
		pg_hmac_update(hmac, (const uint8 *) signed_data, strlen(signed_data)) < 0 ||
		pg_hmac_final(hmac, signature, sizeof(signature)) < 0)
	{
		if (error_message != NULL)
			*error_message = psprintf("could not verify JWT signature: %s",
									  pg_hmac_error(hmac));
		if (hmac != NULL)
			pg_hmac_free(hmac);
		return false;
	}
	pg_hmac_free(hmac);

	encoded_len = pg_b64_enc_len(sizeof(signature));
	encoded = palloc(encoded_len + 1);
	encoded_len = pg_b64_encode(signature, sizeof(signature), encoded, encoded_len);
	encoded[encoded_len] = '\0';
	for (i = 0; i < encoded_len; i++)
	{
		if (encoded[i] == '+')
			encoded[i] = '-';
		else if (encoded[i] == '/')
			encoded[i] = '_';
	}
	while (encoded_len > 0 && encoded[encoded_len - 1] == '=')
		encoded[--encoded_len] = '\0';

	if (strlen(signature_b64) != encoded_len)
		mismatch = 1;
	for (i = 0; i < encoded_len && i < strlen(signature_b64); i++)
		mismatch |= (unsigned char) (encoded[i] ^ signature_b64[i]);
	if (mismatch != 0)
	{
		if (error_message != NULL)
			*error_message = pstrdup("JWT signature verification failed");
		return false;
	}

	if (GraphQLJWTIssuer != NULL && *GraphQLJWTIssuer != '\0')
	{
		char *iss = NULL;

		if (!graphql_http_jsonb_get_top_level_string(payload_jsonb, "iss", &iss) ||
			strcmp(iss, GraphQLJWTIssuer) != 0)
		{
			if (error_message != NULL)
				*error_message = pstrdup("JWT issuer claim did not match");
			return false;
		}
	}
	if (GraphQLJWTAudience != NULL && *GraphQLJWTAudience != '\0')
	{
		char *aud = NULL;

		if (!graphql_http_jsonb_get_top_level_string(payload_jsonb, "aud", &aud) ||
			strcmp(aud, GraphQLJWTAudience) != 0)
		{
			if (error_message != NULL)
				*error_message = pstrdup("JWT audience claim did not match");
			return false;
		}
	}
	if (!graphql_http_jsonb_claim_is_valid_now(payload_jsonb, "exp", true, error_message) ||
		!graphql_http_jsonb_claim_is_valid_now(payload_jsonb, "nbf", false, error_message))
		return false;

	return true;
}

static bool
graphql_http_authenticate(const char *auth_header,
						  const char *requested_role,
						  char **effective_role_name,
						  char **claims_json,
						  int *status_code,
						  char **error_message)
{
	char	   *header_json = NULL;
	char	   *payload_json = NULL;
	char	   *signature_b64 = NULL;
	char	   *signed_data = NULL;
	Jsonb	   *claims_jsonb = NULL;
	char	   *claim_role = NULL;

	*effective_role_name = requested_role ? pstrdup(requested_role) : NULL;
	*claims_json = NULL;

	if (graphql_http_try_admin_password(auth_header,
										requested_role,
										effective_role_name,
										status_code,
										error_message))
		return true;

	if ((auth_header == NULL || *auth_header == '\0') &&
		!GraphQLJWTRequire &&
		(GraphQLAdminPassword == NULL || *GraphQLAdminPassword == '\0'))
		return true;

	if (auth_header == NULL || *auth_header == '\0')
	{
		if (status_code != NULL)
			*status_code = 401;
		if (error_message != NULL)
			*error_message = pstrdup("missing Bearer token");
		return false;
	}

	if (!graphql_http_parse_jwt(auth_header,
								&header_json,
								&payload_json,
								&signature_b64,
								&signed_data,
								error_message) ||
		!graphql_http_verify_jwt_hs256(header_json,
									  payload_json,
									  signature_b64,
									  signed_data,
									  error_message))
	{
		if (status_code != NULL && *status_code == 0)
			*status_code = 401;
		return false;
	}

	*claims_json = pstrdup(payload_json);
	claims_jsonb = DatumGetJsonbP(DirectFunctionCall1(jsonb_in,
													 CStringGetDatum(payload_json)));
	if (GraphQLJWTRoleClaim != NULL && *GraphQLJWTRoleClaim != '\0' &&
		graphql_http_jsonb_get_top_level_string(claims_jsonb,
												GraphQLJWTRoleClaim,
												&claim_role))
	{
		if (*effective_role_name != NULL &&
			strcmp(*effective_role_name, claim_role) != 0)
		{
			if (status_code != NULL)
				*status_code = 403;
			if (error_message != NULL)
				*error_message = pstrdup("requested role does not match verified JWT role claim");
			return false;
		}
		*effective_role_name = claim_role;
	}

	return true;
}

static bool
graphql_http_try_admin_password(const char *auth_header,
								const char *requested_role,
								char **effective_role_name,
								int *status_code,
								char **error_message)
{
	const char *encoded;
	char	   *decoded;
	char	   *separator;
	char	   *username;
	char	   *password;
	int			decoded_len;
	int			max_decoded_len;

	if (auth_header == NULL || *auth_header == '\0')
		return false;
	if (pg_strncasecmp(auth_header, "Basic ", 6) != 0)
		return false;

	if (GraphQLAdminPassword == NULL || *GraphQLAdminPassword == '\0')
	{
		if (status_code != NULL)
			*status_code = 401;
		if (error_message != NULL)
			*error_message = pstrdup("graphql admin password is not configured");
		return false;
	}

	encoded = auth_header + 6;
	while (*encoded == ' ' || *encoded == '\t')
		encoded++;
	if (*encoded == '\0')
	{
		if (status_code != NULL)
			*status_code = 401;
		if (error_message != NULL)
			*error_message = pstrdup("missing HTTP Basic credentials");
		return false;
	}

	max_decoded_len = pg_b64_dec_len(strlen(encoded));
	decoded = palloc(max_decoded_len + 1);
	decoded_len = pg_b64_decode(encoded, strlen(encoded),
								(uint8 *) decoded, max_decoded_len);
	if (decoded_len < 0)
	{
		if (status_code != NULL)
			*status_code = 401;
		if (error_message != NULL)
			*error_message = pstrdup("invalid HTTP Basic credentials");
		return false;
	}
	decoded[decoded_len] = '\0';

	separator = strchr(decoded, ':');
	if (separator == NULL)
	{
		if (status_code != NULL)
			*status_code = 401;
		if (error_message != NULL)
			*error_message = pstrdup("malformed HTTP Basic credentials");
		return false;
	}

	*separator = '\0';
	username = decoded;
	password = separator + 1;

	if (strcmp(username, "admin") != 0 ||
		strcmp(password, GraphQLAdminPassword) != 0)
	{
		if (status_code != NULL)
			*status_code = 401;
		if (error_message != NULL)
			*error_message = pstrdup("invalid GraphQL admin credentials");
		return false;
	}

	if (requested_role != NULL && *requested_role != '\0')
		*effective_role_name = pstrdup(requested_role);
	else
		*effective_role_name = pstrdup(GetUserNameFromId(GetUserId(), false));

	return true;
}

static bool
graphql_http_detect_operation_type(const char *query_text,
								   const char *operation_name,
								   GraphQLOperationType *operation_type,
								   char **error_message)
{
	MemoryContext mcxt;
	MemoryContext oldcxt;
	GraphQLDocument *document;
	GraphQLOperation *match = NULL;
	ListCell   *lc;

	*operation_type = GRAPHQL_OP_QUERY;
	mcxt = AllocSetContextCreate(CurrentMemoryContext,
								 "GraphQL HTTP classify",
								 ALLOCSET_DEFAULT_SIZES);
	oldcxt = MemoryContextSwitchTo(mcxt);
	document = GraphQLParseDocument(query_text, mcxt, error_message);
	if (document == NULL)
	{
		MemoryContextSwitchTo(oldcxt);
		MemoryContextDelete(mcxt);
		return false;
	}

	if (operation_name == NULL || *operation_name == '\0')
	{
		if (list_length(document->operations) > 1)
		{
			if (error_message != NULL)
				*error_message = pstrdup("GraphQL plan error: operationName is required when the document contains multiple operations");
			MemoryContextSwitchTo(oldcxt);
			MemoryContextDelete(mcxt);
			return false;
		}
		match = linitial(document->operations);
	}
	else
	{
		foreach(lc, document->operations)
		{
			GraphQLOperation *operation = lfirst(lc);

			if (operation->name != NULL && strcmp(operation->name, operation_name) == 0)
			{
				match = operation;
				break;
			}
		}
		if (match == NULL)
		{
			if (error_message != NULL)
				*error_message = psprintf("GraphQL plan error: operation \"%s\" was not found in the document",
										  operation_name);
			MemoryContextSwitchTo(oldcxt);
			MemoryContextDelete(mcxt);
			return false;
		}
	}

	*operation_type = match->type;
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(mcxt);
	return true;
}

static bool
graphql_http_is_websocket_upgrade(const char *request,
								  char **path,
								  char **role_name,
								  char **auth_header,
								  char **error_message)
{
	const char *line_end;
	const char *path_start;
	const char *path_end;
	char	   *upgrade = NULL;
	char	   *connection = NULL;

	line_end = strstr(request, "\r\n");
	if (line_end == NULL)
		return false;
	if (strncmp(request, "GET ", 4) != 0)
		return false;

	path_start = request + 4;
	path_end = strchr(path_start, ' ');
	if (path_end == NULL || path_end >= line_end)
	{
		if (error_message != NULL)
			*error_message = pstrdup("malformed WebSocket request path");
		return false;
	}

	*path = pnstrdup(path_start, path_end - path_start);
	upgrade = graphql_http_find_header(request, "Upgrade");
	connection = graphql_http_find_header(request, "Connection");
	*role_name = graphql_http_find_header(request, "X-GraphQL-Role");
	*auth_header = graphql_http_find_header(request, "Authorization");

	if (upgrade == NULL || connection == NULL)
		return false;
	if (pg_strcasecmp(upgrade, "websocket") != 0)
		return false;
	if (strstr(connection, "Upgrade") == NULL &&
		strstr(connection, "upgrade") == NULL)
		return false;

	if (strcmp(*path, GRAPHQL_HTTP_WS_PATH) != 0 &&
		strcmp(*path, GRAPHQL_HTTP_ALT_PATH) != 0 &&
		strcmp(*path, GRAPHQL_HTTP_PATH) != 0)
	{
		if (error_message != NULL)
			*error_message = pstrdup("unknown GraphQL WebSocket path");
		return false;
	}

	return true;
}

static bool
graphql_http_handle_websocket(pgsocket client_sock,
							  const char *request,
							  const char *role_name,
							  const char *auth_header,
							  char **error_message)
{
	char	   *sec_key = NULL;
	char	   *accept = NULL;
	char	   *protocol = NULL;
	char	   *last_payload = NULL;
	char	   *subscription_id = NULL;
	char	   *subscription_query = NULL;
	char	   *subscription_operation_name = NULL;
	char	   *subscription_variables_json = NULL;
	char	   *effective_role_name = NULL;
	char	   *claims_json = NULL;
	List	   *channels = NIL;
	bool		acked = false;
	int			idle_timeouts = 0;

	sec_key = graphql_http_find_header(request, "Sec-WebSocket-Key");
	if (sec_key == NULL || *sec_key == '\0')
	{
		if (error_message != NULL)
			*error_message = pstrdup("missing Sec-WebSocket-Key header");
		return false;
	}

	protocol = graphql_http_find_header(request, "Sec-WebSocket-Protocol");
	if (protocol != NULL &&
		strstr(protocol, "graphql-transport-ws") != NULL)
		protocol = pstrdup("graphql-transport-ws");
	else
		protocol = NULL;

	accept = graphql_http_build_websocket_accept(sec_key);
	if (accept == NULL ||
		!graphql_http_send_websocket_upgrade(client_sock, accept, protocol))
		return false;

	if (!graphql_http_authenticate(auth_header,
								   role_name,
								   &effective_role_name,
								   &claims_json,
								   NULL,
								   error_message))
		return false;

	for (;;)
	{
		int			rc;

		rc = WaitLatchOrSocket(MyLatch,
							   WL_LATCH_SET | WL_SOCKET_READABLE | WL_EXIT_ON_PM_DEATH | WL_TIMEOUT,
							   client_sock,
							   GraphQLWebsocketIdleTimeoutMs,
							   GraphQLHTTPWaitEvent);
		if (rc & WL_LATCH_SET)
		{
			idle_timeouts = 0;
			ResetLatch(MyLatch);
			CHECK_FOR_INTERRUPTS();
			if (notifyInterruptPending)
			{
				GraphQLHTTPSubscriptionWake = false;
				ProcessNotifyInterrupt(false);
				if (GraphQLHTTPSubscriptionWake &&
					subscription_query != NULL &&
					subscription_id != NULL)
				{
					char	   *payload = NULL;
					char	   *local_error = NULL;
					int			status_code = 0;

					if (!graphql_http_execute(subscription_query,
											  subscription_operation_name,
											  subscription_variables_json,
											  effective_role_name,
											  auth_header,
											  &payload,
											  &status_code,
											  &local_error))
					{
						char	   *error_payload = graphql_http_build_error(local_error);

						elog(LOG, "GraphQL websocket refresh failed: %s",
							 local_error ? local_error : "unknown error");
						(void) graphql_http_websocket_send_json_message(client_sock,
																	   "error",
																	   subscription_id,
																	   error_payload);
						return true;
					}
					if (last_payload == NULL || strcmp(last_payload, payload) != 0)
					{
						if (!graphql_http_websocket_send_json_message(client_sock,
																	 "next",
																	 subscription_id,
																	 payload))
							return true;
						last_payload = payload;
					}
				}
			}
		}
		if ((rc & WL_TIMEOUT) != 0)
		{
			idle_timeouts++;
			if (idle_timeouts == 1)
			{
				if (!graphql_http_websocket_send_pong(client_sock, NULL, 0))
					return true;
				continue;
			}
			(void) graphql_http_websocket_send_close(client_sock, 1001,
													"idle timeout");
			break;
		}

		if (rc & WL_SOCKET_READABLE)
		{
			int			opcode = 0;
			char	   *frame_payload = NULL;
			int			payload_len = 0;
			bool		closed = false;

			idle_timeouts = 0;

			if (!graphql_http_websocket_read_frame(client_sock, &opcode,
												   &frame_payload, &payload_len,
												   &closed, error_message))
				return false;
			if (closed)
				break;

			if (opcode == 0x9)
			{
				if (!graphql_http_websocket_send_pong(client_sock,
													 frame_payload,
													 payload_len))
					return true;
				continue;
			}
			else if (opcode == 0x8)
				break;
			else if (opcode == 0x1)
			{
				GraphQLWebsocketMessage message;

				memset(&message, 0, sizeof(message));
				if (!graphql_http_parse_websocket_message(frame_payload, &message,
														 error_message))
					return false;

				if (strcmp(message.type, "connection_init") == 0)
				{
					if (!graphql_http_websocket_send_json_message(client_sock,
																 "connection_ack",
																 NULL,
																 NULL))
						return true;
					acked = true;
				}
				else if (strcmp(message.type, "ping") == 0)
				{
					if (!graphql_http_websocket_send_json_message(client_sock,
																 "pong",
																 NULL,
																 message.payload_json))
						return true;
				}
				else if (strcmp(message.type, "complete") == 0)
					break;
				else if (strcmp(message.type, "subscribe") == 0)
				{
					Oid			roleid = GetUserId();
					char	   *local_error = NULL;

					if (!acked &&
						!graphql_http_websocket_send_json_message(client_sock,
																 "connection_ack",
																 NULL,
																 NULL))
						return true;

					if (effective_role_name != NULL)
						roleid = get_role_oid(effective_role_name, true);
					if (!OidIsValid(roleid))
					{
						(void) graphql_http_websocket_fail_subscription(client_sock,
																	   message.id,
																	   psprintf("unknown role \"%s\"",
																			 effective_role_name));
						continue;
					}

					if (channels != NIL)
						graphql_http_unlisten_all_channels();

					subscription_id = message.id ? pstrdup(message.id) : pstrdup("1");
					(void) graphql_http_extract_json_string(message.payload_json,
															"query",
															&subscription_query);
					(void) graphql_http_extract_json_string(message.payload_json,
															"operationName",
															&subscription_operation_name);
					(void) graphql_http_extract_json_value(message.payload_json,
														   "variables",
														   &subscription_variables_json);
					if (subscription_query == NULL)
					{
						(void) graphql_http_websocket_fail_subscription(client_sock,
																	   subscription_id,
																	   "subscribe payload must include a GraphQL query");
						continue;
					}

					channels = graphql_http_subscription_channels(subscription_query,
															   subscription_operation_name,
															   roleid,
															   &local_error);
					if (channels == NIL && local_error != NULL)
					{
						(void) graphql_http_websocket_fail_subscription(client_sock,
																	   subscription_id,
																	   local_error);
						continue;
					}
					if (!graphql_http_listen_channels(channels, &local_error))
					{
						(void) graphql_http_websocket_fail_subscription(client_sock,
																	   subscription_id,
																	   local_error);
						continue;
					}

					GraphQLHTTPActiveNotifyChannels = channels;
					NotifyDeliver_hook = graphql_http_notify_deliver_hook;

					if (!graphql_http_execute(subscription_query,
											  subscription_operation_name,
											  subscription_variables_json,
											  effective_role_name,
											  auth_header,
											  &last_payload,
											  &rc,
											  &local_error))
					{
						char	   *error_payload = graphql_http_build_error(local_error);

						elog(LOG, "GraphQL websocket initial execute failed: %s",
							 local_error ? local_error : "unknown error");
						(void) graphql_http_websocket_send_json_message(client_sock,
																	   "error",
																	   subscription_id,
																	   error_payload);
						continue;
					}
					if (!graphql_http_websocket_send_json_message(client_sock,
																 "next",
																 subscription_id,
																 last_payload))
						return true;
				}
			}
		}
	}

	NotifyDeliver_hook = NULL;
	GraphQLHTTPActiveNotifyChannels = NIL;
	graphql_http_unlisten_all_channels();
	(void) graphql_http_websocket_send_close(client_sock, 1000, "ok");
	return true;
}

static char *
graphql_http_build_websocket_accept(const char *sec_key)
{
	pg_cryptohash_ctx *ctx;
	uint8		digest[20];
	int			encoded_len;
	char	   *accept_key;
	char	   *source;

	source = psprintf("%s%s", sec_key, GRAPHQL_HTTP_WS_GUID);
	ctx = pg_cryptohash_create(PG_SHA1);
	if (ctx == NULL)
		return NULL;
	if (pg_cryptohash_init(ctx) < 0 ||
		pg_cryptohash_update(ctx, (const uint8 *) source, strlen(source)) < 0 ||
		pg_cryptohash_final(ctx, digest, sizeof(digest)) < 0)
	{
		pg_cryptohash_free(ctx);
		return NULL;
	}
	pg_cryptohash_free(ctx);

	encoded_len = pg_b64_enc_len(sizeof(digest));
	accept_key = palloc0(encoded_len + 1);
	encoded_len = pg_b64_encode(digest, sizeof(digest), accept_key, encoded_len);
	accept_key[encoded_len] = '\0';
	return accept_key;
}

static bool
graphql_http_send_websocket_upgrade(pgsocket client_sock,
									const char *sec_accept,
									const char *protocol)
{
	StringInfoData response;
	bool		wrote;

	initStringInfo(&response);
	appendStringInfo(&response,
					 "HTTP/1.1 101 Switching Protocols\r\n"
					 "Upgrade: websocket\r\n"
					 "Connection: Upgrade\r\n"
					 "Sec-WebSocket-Accept: %s\r\n",
					 sec_accept);
	if (protocol != NULL)
		appendStringInfo(&response, "Sec-WebSocket-Protocol: %s\r\n", protocol);
	appendStringInfoString(&response, "\r\n");
	wrote = graphql_http_send_all(client_sock, response.data, response.len);
	pfree(response.data);
	return wrote;
}

static bool
graphql_http_websocket_send_text(pgsocket client_sock, const char *payload)
{
	StringInfoData frame;
	size_t		len = strlen(payload);

	initStringInfo(&frame);
	appendStringInfoChar(&frame, (char) 0x81);
	if (len < 126)
		appendStringInfoChar(&frame, (char) len);
	else if (len <= 0xFFFF)
	{
		appendStringInfoChar(&frame, 126);
		appendStringInfoChar(&frame, (len >> 8) & 0xFF);
		appendStringInfoChar(&frame, len & 0xFF);
	}
	else
	{
		appendStringInfoChar(&frame, 127);
		for (int i = 7; i >= 0; i--)
			appendStringInfoChar(&frame, (len >> (i * 8)) & 0xFF);
	}
	appendBinaryStringInfo(&frame, payload, len);
	return graphql_http_send_all(client_sock, frame.data, frame.len);
}

static bool
graphql_http_websocket_send_json_message(pgsocket client_sock,
										 const char *type,
										 const char *id,
										 const char *payload_json)
{
	StringInfoData buf;

	initStringInfo(&buf);
	appendStringInfo(&buf, "{\"type\":\"%s\"", type);
	if (id != NULL)
		appendStringInfo(&buf, ",\"id\":\"%s\"", id);
	if (payload_json != NULL)
		appendStringInfo(&buf, ",\"payload\":%s", payload_json);
	appendStringInfoChar(&buf, '}');
	return graphql_http_websocket_send_text(client_sock, buf.data);
}

static bool
graphql_http_websocket_send_pong(pgsocket client_sock,
								 const char *payload,
								 int payload_len)
{
	StringInfoData frame;

	initStringInfo(&frame);
	appendStringInfoChar(&frame, (char) 0x8A);
	appendStringInfoChar(&frame, (char) payload_len);
	if (payload_len > 0)
		appendBinaryStringInfo(&frame, payload, payload_len);
	return graphql_http_send_all(client_sock, frame.data, frame.len);
}

static bool
graphql_http_websocket_send_close(pgsocket client_sock,
								  uint16 code,
								  const char *reason)
{
	StringInfoData frame;
	size_t		reason_len = reason ? strlen(reason) : 0;
	size_t		payload_len = 2 + reason_len;

	initStringInfo(&frame);
	appendStringInfoChar(&frame, (char) 0x88);
	appendStringInfoChar(&frame, (char) payload_len);
	appendStringInfoChar(&frame, (code >> 8) & 0xFF);
	appendStringInfoChar(&frame, code & 0xFF);
	if (reason_len > 0)
		appendBinaryStringInfo(&frame, reason, reason_len);
	return graphql_http_send_all(client_sock, frame.data, frame.len);
}

static bool
graphql_http_read_exact(pgsocket sock, char *buf, size_t len)
{
	size_t		got = 0;

	while (got < len)
	{
		ssize_t		rc;

		if (!graphql_http_wait_socket(sock, WL_SOCKET_READABLE,
									  GRAPHQL_HTTP_IO_WAIT_MS))
			return false;
		rc = recv(sock, buf + got, len - got, 0);
		if (rc <= 0)
			return false;
		got += rc;
	}
	return true;
}

static bool
graphql_http_websocket_read_frame(pgsocket client_sock,
								  int *opcode,
								  char **payload,
								  int *payload_len,
								  bool *closed,
								  char **error_message)
{
	unsigned char header[2];
	unsigned char masking_key[4];
	uint64		frame_len = 0;
	bool		masked;

	*closed = false;
	if (!graphql_http_read_exact(client_sock, (char *) header, 2))
	{
		*closed = true;
		return true;
	}

	*opcode = header[0] & 0x0F;
	masked = ((header[1] & 0x80) != 0);
	frame_len = (header[1] & 0x7F);

	if (frame_len == 126)
	{
		unsigned char ext[2];

		if (!graphql_http_read_exact(client_sock, (char *) ext, 2))
			return false;
		frame_len = (((uint64) ext[0]) << 8) | ext[1];
	}
	else if (frame_len == 127)
	{
		unsigned char ext[8];

		if (!graphql_http_read_exact(client_sock, (char *) ext, 8))
			return false;
		frame_len = 0;
		for (int i = 0; i < 8; i++)
			frame_len = (frame_len << 8) | ext[i];
	}

	if (!masked)
	{
		if (error_message != NULL)
			*error_message = pstrdup("client WebSocket frames must be masked");
		return false;
	}
	if (frame_len > GRAPHQL_HTTP_WS_MAX_FRAME_BYTES)
	{
		if (error_message != NULL)
			*error_message = pstrdup("WebSocket frame exceeds maximum size");
		return false;
	}

	if (!graphql_http_read_exact(client_sock, (char *) masking_key, 4))
		return false;

	*payload = palloc0(frame_len + 1);
	*payload_len = (int) frame_len;
	if (frame_len > 0 &&
		!graphql_http_read_exact(client_sock, *payload, frame_len))
		return false;

	for (uint64 i = 0; i < frame_len; i++)
		(*payload)[i] ^= masking_key[i % 4];
	(*payload)[frame_len] = '\0';
	return true;
}

static bool
graphql_http_parse_websocket_message(const char *payload,
									 GraphQLWebsocketMessage *message,
									 char **error_message)
{
	if (!graphql_http_extract_json_string(payload, "type", &message->type))
	{
		if (error_message != NULL)
			*error_message = pstrdup("WebSocket message must include a type");
		return false;
	}
	(void) graphql_http_extract_json_string(payload, "id", &message->id);
	(void) graphql_http_extract_json_value(payload, "payload", &message->payload_json);
	return true;
}

static void
graphql_http_collect_subscription_relids(const GraphQLPlanNode *node,
										 Bitmapset **relids)
{
	ListCell   *lc;

	if (node->relid != InvalidOid)
		*relids = bms_add_member(*relids, node->relid);

	foreach(lc, node->children)
		graphql_http_collect_subscription_relids(lfirst(lc), relids);
}

static List *
graphql_http_subscription_channels(const char *query,
								   const char *operation_name,
								   Oid roleid,
								   char **error_message)
{
	MemoryContext mcxt;
	MemoryContext oldcxt;
	GraphQLDocument *document;
	GraphQLCompiledQuery *compiled;
	const GraphQLSchema *schema;
	List	   *channels = NIL;
	Bitmapset  *relids = NULL;
	ListCell   *lc;
	int			relid = -1;
	bool		started_tx = false;

	mcxt = AllocSetContextCreate(CurrentMemoryContext,
								 "GraphQL WS subscription compile",
								 ALLOCSET_DEFAULT_SIZES);
	oldcxt = MemoryContextSwitchTo(mcxt);
	PG_TRY();
	{
		StartTransactionCommand();
		PushCopiedSnapshot(GetTransactionSnapshot());
		started_tx = true;

		schema = GetGraphQLSchemaSnapshot(roleid);
		document = GraphQLParseDocument(query, mcxt, error_message);
		if (document == NULL)
			PG_RE_THROW();
		compiled = GraphQLCompileDocument(schema, roleid, document, operation_name,
										  mcxt, error_message);
		if (compiled == NULL)
			PG_RE_THROW();

		foreach(lc, compiled->roots)
			graphql_http_collect_subscription_relids(lfirst(lc), &relids);

		while ((relid = bms_next_member(relids, relid)) >= 0)
			channels = lappend(channels,
							   GraphQLBuildSubscriptionChannel(MyDatabaseId,
															   (Oid) relid,
															   CurrentMemoryContext));

		PopActiveSnapshot();
		CommitTransactionCommand();
		started_tx = false;
	}
	PG_CATCH();
	{
		ErrorData  *edata = CopyErrorData();

		FlushErrorState();
		if (started_tx)
		{
			PopActiveSnapshot();
			AbortCurrentTransaction();
		}
		if (error_message != NULL && *error_message == NULL)
			*error_message = pstrdup(edata->message ? edata->message :
									 "subscription compilation failed");
		channels = NIL;
	}
	PG_END_TRY();

	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(mcxt);
	return channels;
}

static bool
graphql_http_listen_channels(List *channels, char **error_message)
{
	ListCell   *lc;

	StartTransactionCommand();
	PG_TRY();
	{
		foreach(lc, channels)
			Async_Listen((char *) lfirst(lc));
		CommitTransactionCommand();
	}
	PG_CATCH();
	{
		ErrorData  *edata;

		edata = CopyErrorData();
		FlushErrorState();
		if (error_message != NULL)
			*error_message = pstrdup(edata->message);
		AbortCurrentTransaction();
		return false;
	}
	PG_END_TRY();
	return true;
}

static void
graphql_http_unlisten_all_channels(void)
{
	StartTransactionCommand();
	PG_TRY();
	{
		Async_UnlistenAll();
		CommitTransactionCommand();
	}
	PG_CATCH();
	{
		FlushErrorState();
		AbortCurrentTransaction();
	}
	PG_END_TRY();
}

static bool
graphql_http_notify_deliver_hook(const char *channel,
								 const char *payload,
								 int32 srcPid)
{
	ListCell   *lc;

	(void) payload;
	(void) srcPid;
	foreach(lc, GraphQLHTTPActiveNotifyChannels)
	{
		if (strcmp(channel, (char *) lfirst(lc)) == 0)
		{
			GraphQLHTTPSubscriptionWake = true;
			return true;
		}
	}
	return false;
}

static bool
graphql_http_websocket_fail_subscription(pgsocket client_sock,
										 const char *id,
										 const char *message)
{
	char	   *error_payload = graphql_http_build_error(message);

	return graphql_http_websocket_send_json_message(client_sock,
													"error",
													id,
													error_payload);
}

static bool
graphql_http_execute(const char *query,
					 const char *operation_name,
					 const char *variables_json,
					 const char *role_name,
					 const char *auth_header,
					 char **payload,
					 int *status_code,
					 char **error_message)
{
	MemoryContext mcxt;
	MemoryContext caller_mcxt = CurrentMemoryContext;
	Jsonb	   *result = NULL;
	Jsonb	   *claims_jsonb = NULL;
	Oid			roleid = GetUserId();
	Oid			saved_userid;
	int			saved_sec_context;
	volatile Oid save_userid;
	volatile int save_sec_context;
	char	   *effective_role_name = NULL;
	char	   *claims_json = NULL;
	volatile bool switched_role = false;
	bool		had_exception = false;
	bool		succeeded = false;

	mcxt = AllocSetContextCreate(CurrentMemoryContext,
								 "GraphQL HTTP request",
								 ALLOCSET_DEFAULT_SIZES);

	StartTransactionCommand();
	PushCopiedSnapshot(GetTransactionSnapshot());

	if (!graphql_http_authenticate(auth_header,
								   role_name,
								   &effective_role_name,
								   &claims_json,
								   status_code,
								   error_message))
	{
		PopActiveSnapshot();
		AbortCurrentTransaction();
		MemoryContextDelete(mcxt);
		return false;
	}

	if (effective_role_name != NULL && *effective_role_name != '\0')
	{
		roleid = get_role_oid(effective_role_name, true);
		if (!OidIsValid(roleid))
		{
			*status_code = 400;
			*error_message = psprintf("unknown role \"%s\"", effective_role_name);
			PopActiveSnapshot();
			AbortCurrentTransaction();
			MemoryContextDelete(mcxt);
			return false;
		}
	}

	GetUserIdAndSecContext(&saved_userid, &saved_sec_context);
	save_userid = saved_userid;
	save_sec_context = saved_sec_context;

	PG_TRY();
	{
		if (roleid != save_userid)
		{
			SetUserIdAndSecContext(roleid,
								   save_sec_context | SECURITY_LOCAL_USERID_CHANGE);
			switched_role = true;
		}
		if (claims_json != NULL)
		{
			claims_jsonb = DatumGetJsonbP(DirectFunctionCall1(jsonb_in,
															 CStringGetDatum(claims_json)));
			if (!graphql_http_apply_claim_settings(claims_jsonb, error_message))
			{
				*status_code = 400;
				PG_RE_THROW();
			}
		}
		if (effective_role_name != NULL)
			(void) set_config_option("jwt.role",
									 effective_role_name,
									 PGC_SUSET,
									 PGC_S_SESSION,
									 GUC_ACTION_LOCAL,
									 true,
									 0,
									 false);

		result = GraphQLExecuteRequest(query, operation_name, variables_json,
									   roleid, mcxt, error_message);
		if (result == NULL)
		{
			*status_code = 400;
			if (*error_message == NULL)
				*error_message = pstrdup("GraphQL execution failed");
		}
		else
		{
			char	   *local_payload = graphql_http_build_success(result);

			*payload = MemoryContextStrdup(caller_mcxt, local_payload);
			*status_code = 200;
			succeeded = true;
		}
	}
	PG_CATCH();
	{
		ErrorData  *edata;

		had_exception = true;
		MemoryContextSwitchTo(mcxt);
		edata = CopyErrorData();
		FlushErrorState();

		if (*error_message == NULL)
			*error_message = MemoryContextStrdup(caller_mcxt,
												 edata->message ? edata->message : "GraphQL execution failed");
		*status_code = (*status_code == 0) ? 500 : *status_code;

		if (switched_role)
			SetUserIdAndSecContext(save_userid, save_sec_context);
		PopActiveSnapshot();
		AbortCurrentTransaction();
	}
	PG_END_TRY();

	if (!succeeded)
	{
		if (!had_exception)
		{
			if (switched_role)
				SetUserIdAndSecContext(save_userid, save_sec_context);
			PopActiveSnapshot();
			AbortCurrentTransaction();
		}
		if (*error_message != NULL)
			*error_message = MemoryContextStrdup(caller_mcxt, *error_message);
		MemoryContextDelete(mcxt);
		return false;
	}

	if (switched_role)
		SetUserIdAndSecContext(save_userid, save_sec_context);

	PopActiveSnapshot();
	CommitTransactionCommand();
	MemoryContextDelete(mcxt);
	return true;
}

static char *
graphql_http_build_success(Jsonb *data)
{
	char	   *json;

	json = JsonbToCString(NULL, &data->root, 0);
	return psprintf("{\"data\":%s}", json);
}

static char *
graphql_http_build_error(const char *message)
{
	char	   *escaped = graphql_http_escape_json(message ? message : "unknown error");

	return psprintf("{\"errors\":[{\"message\":\"%s\"}]}", escaped);
}

static char *
graphql_http_escape_json(const char *value)
{
	StringInfoData buf;
	const unsigned char *ptr;

	initStringInfo(&buf);
	for (ptr = (const unsigned char *) value; *ptr != '\0'; ptr++)
	{
		switch (*ptr)
		{
			case '\\':
				appendStringInfoString(&buf, "\\\\");
				break;
			case '"':
				appendStringInfoString(&buf, "\\\"");
				break;
			case '\n':
				appendStringInfoString(&buf, "\\n");
				break;
			case '\r':
				appendStringInfoString(&buf, "\\r");
				break;
			case '\t':
				appendStringInfoString(&buf, "\\t");
				break;
			default:
				appendStringInfoChar(&buf, (char) *ptr);
				break;
		}
	}

	return buf.data;
}

static void
graphql_http_send_response(pgsocket client_sock, int status_code, const char *body,
						   bool close_connection)
{
	StringInfoData response;
	bool		wrote = false;

	initStringInfo(&response);
	appendStringInfo(&response,
					 "HTTP/1.1 %d %s\r\n"
					 "Content-Type: application/json\r\n"
					 "Content-Length: %zu\r\n"
					 "Connection: %s\r\n"
					 "\r\n"
					 "%s",
					 status_code,
					 graphql_http_status_text(status_code),
					 strlen(body),
					 close_connection ? "close" : "keep-alive",
					 body);
	wrote = graphql_http_send_all(client_sock, response.data, response.len);
	if (close_connection)
		graphql_http_finish_client(client_sock);
	if (!wrote)
		ereport(LOG,
				(errmsg("could not fully write GraphQL HTTP response before closing client socket")));
}

static bool
graphql_http_request_wants_close(const char *request)
{
	char	   *connection;
	const char *line_end;

	connection = graphql_http_find_header(request, "Connection");
	if (connection != NULL && pg_strcasecmp(connection, "close") == 0)
		return true;
	if (connection != NULL && pg_strcasecmp(connection, "keep-alive") == 0)
		return false;

	line_end = strstr(request, "\r\n");
	if (line_end != NULL && line_end - request >= 8 &&
		pg_strncasecmp(line_end - 8, "HTTP/1.0", 8) == 0)
		return true;

	return false;
}

static bool
graphql_http_send_all(pgsocket sock, const char *buf, size_t len)
{
	size_t		sent = 0;

	while (sent < len)
	{
		ssize_t		rc;

		if (!graphql_http_wait_socket(sock, WL_SOCKET_WRITEABLE,
									  GRAPHQL_HTTP_IO_WAIT_MS))
			return false;
		CHECK_FOR_INTERRUPTS();
		rc = send(sock, buf + sent, len - sent, 0);

		if (rc <= 0)
			return false;
		sent += rc;
	}

	return true;
}

static void
graphql_http_finish_client(pgsocket client_sock)
{
	if (client_sock == PGINVALID_SOCKET)
		return;

	if (shutdown(client_sock, SHUT_WR) != 0 &&
		errno != ENOTCONN)
		ereport(LOG,
				(errmsg("could not shutdown GraphQL HTTP client socket: %m")));
}

static const char *
graphql_http_status_text(int status_code)
{
	switch (status_code)
	{
		case 200:
			return "OK";
		case 401:
			return "Unauthorized";
		case 403:
			return "Forbidden";
		case 400:
			return "Bad Request";
		case 404:
			return "Not Found";
		default:
			return "Internal Server Error";
	}
}
