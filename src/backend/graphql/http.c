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
#include <unistd.h>

#include "access/xact.h"
#include "catalog/namespace.h"
#include "common/ip.h"
#include "graphql/executor.h"
#include "graphql/graphql.h"
#include "lib/stringinfo.h"
#include "libpq/libpq.h"
#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/jsonb.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/wait_event.h"

#define GRAPHQL_HTTP_PATH "/graphql"
#define GRAPHQL_HTTP_ALT_PATH "/postgres/graphql"
#define GRAPHQL_HTTP_MAX_LISTEN 8
#define GRAPHQL_HTTP_MAX_REQUEST_BYTES (1024 * 1024)
#define GRAPHQL_HTTP_IO_WAIT_MS 1000
#define GRAPHQL_HTTP_REQUEST_TIMEOUT_MS 30000

static uint32 GraphQLHTTPWaitEvent = 0;
static pgsocket GraphQLHTTPListenSocket = PGINVALID_SOCKET;

void		GraphQLHTTPMain(Datum main_arg);
static pgsocket graphql_http_open_reuseport_listener(void);
static void graphql_http_cleanup(int code, Datum arg);
static void graphql_http_serve_forever(pgsocket server_sock);
static void graphql_http_handle_client(pgsocket client_sock);
static bool graphql_http_read_request(pgsocket client_sock, StringInfo request);
static bool graphql_http_wait_socket(pgsocket sock, int wake_events, long timeout_ms);
static bool graphql_http_extract_request(const char *request,
										 char **path,
										 char **query,
										 char **operation_name,
										 char **variables_json,
										 char **role_name,
										 char **error_message);
static bool graphql_http_extract_json_string(const char *body,
											 const char *key,
											 char **value);
static bool graphql_http_extract_json_value(const char *body,
											const char *key,
											char **value);
static char *graphql_http_json_unescape(const char *start, int len);
static char *graphql_http_find_header(const char *headers, const char *name);
static bool graphql_http_execute(const char *query,
								 const char *operation_name,
								 const char *variables_json,
								 const char *role_name,
								 char **payload,
								 int *status_code,
								 char **error_message);
static char *graphql_http_build_success(Jsonb *data);
static char *graphql_http_build_error(const char *message);
static char *graphql_http_escape_json(const char *value);
static void graphql_http_send_response(pgsocket client_sock,
									   int status_code,
									   const char *body);
static bool graphql_http_send_all(pgsocket sock, const char *buf, size_t len);
static void graphql_http_finish_client(pgsocket client_sock);
static const char *graphql_http_status_text(int status_code);

static void
graphql_http_cleanup(int code, Datum arg)
{
	(void) code;
	(void) arg;
	if (GraphQLHTTPListenSocket != PGINVALID_SOCKET)
	{
		(void) closesocket(GraphQLHTTPListenSocket);
		GraphQLHTTPListenSocket = PGINVALID_SOCKET;
	}
}

void
GraphQLHTTPRegister(void)
{
	BackgroundWorker bgw;

	if (!GraphQLHTTPEnabled || IsBinaryUpgrade)
		return;

	for (int worker_idx = 0; worker_idx < Max(GraphQLHTTPWorkers, 1); worker_idx++)
	{
		memset(&bgw, 0, sizeof(bgw));
		bgw.bgw_flags = BGWORKER_SHMEM_ACCESS |
			BGWORKER_BACKEND_DATABASE_CONNECTION;
		bgw.bgw_start_time = BgWorkerStart_RecoveryFinished;
		snprintf(bgw.bgw_library_name, MAXPGPATH, "postgres");
		snprintf(bgw.bgw_function_name, BGW_MAXLEN, "GraphQLHTTPMain");
		snprintf(bgw.bgw_name, BGW_MAXLEN, "graphql http ingress %d", worker_idx);
		snprintf(bgw.bgw_type, BGW_MAXLEN, "graphql http ingress");
		bgw.bgw_restart_time = 1;
		bgw.bgw_notify_pid = 0;
		bgw.bgw_main_arg = Int32GetDatum(worker_idx);

		RegisterBackgroundWorker(&bgw);
	}
}

void
GraphQLHTTPMain(Datum main_arg)
{
	pgsocket	listen_socks[GRAPHQL_HTTP_MAX_LISTEN];
	int			num_listen_socks = 0;
	uint32		wait_event;
	int			worker_idx = DatumGetInt32(main_arg);

	BackgroundWorkerUnblockSignals();
	BackgroundWorkerInitializeConnection(GraphQLHTTPDatabase, NULL, 0);
	InitGraphQLSubsystem();

	if (GraphQLHTTPWorkers > 1)
	{
		listen_socks[0] = graphql_http_open_reuseport_listener();
		num_listen_socks = 1;
	}
	else
	{
		if (ListenServerPort(AF_UNSPEC,
							 GraphQLHTTPListenAddress,
							 (unsigned short) GraphQLHTTPPort,
							 NULL,
							 listen_socks,
							 &num_listen_socks,
							 GRAPHQL_HTTP_MAX_LISTEN) != STATUS_OK)
			ereport(FATAL,
					(errmsg("could not start GraphQL HTTP listener on %s:%d",
							GraphQLHTTPListenAddress, GraphQLHTTPPort)));
		if (num_listen_socks <= 0)
			ereport(FATAL,
					(errmsg("GraphQL HTTP listener did not open any sockets")));
	}

	wait_event = WaitEventExtensionNew("GraphQLHttpAccept");
	GraphQLHTTPWaitEvent = wait_event;
	GraphQLHTTPListenSocket = listen_socks[0];
	on_proc_exit(graphql_http_cleanup, (Datum) 0);
	ereport(LOG,
			(errmsg("graphql http worker %d listening on %s:%d",
					worker_idx,
					GraphQLHTTPListenAddress,
					GraphQLHTTPPort)));
	graphql_http_serve_forever(listen_socks[0]);
	pg_unreachable();
}

static pgsocket
graphql_http_open_reuseport_listener(void)
{
	pgsocket	sock;
	int			optval = 1;
	struct sockaddr_in addr;

	if (strcmp(GraphQLHTTPListenAddress, "127.0.0.1") != 0 &&
		strcmp(GraphQLHTTPListenAddress, "0.0.0.0") != 0)
		ereport(FATAL,
				(errmsg("graphql.http_workers currently requires an IPv4 listen address such as 127.0.0.1")));

	sock = socket(AF_INET, SOCK_STREAM, 0);
	if (sock == PGINVALID_SOCKET)
		ereport(FATAL, (errmsg("could not create GraphQL HTTP socket: %m")));

	if (setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
				   (char *) &optval, sizeof(optval)) < 0)
		ereport(FATAL, (errmsg("could not set SO_REUSEADDR on GraphQL HTTP socket: %m")));
#ifdef SO_REUSEPORT
	if (setsockopt(sock, SOL_SOCKET, SO_REUSEPORT,
				   (char *) &optval, sizeof(optval)) < 0)
		ereport(FATAL, (errmsg("could not set SO_REUSEPORT on GraphQL HTTP socket: %m")));
#else
	ereport(FATAL,
			(errmsg("graphql.http_workers requires SO_REUSEPORT support on this platform")));
#endif

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16) GraphQLHTTPPort);
	if (inet_pton(AF_INET, GraphQLHTTPListenAddress, &addr.sin_addr) != 1)
		ereport(FATAL,
				(errmsg("could not parse GraphQL HTTP listen address \"%s\"",
						GraphQLHTTPListenAddress)));

	if (bind(sock, (struct sockaddr *) &addr, sizeof(addr)) < 0)
		ereport(FATAL,
				(errmsg("could not bind GraphQL HTTP socket on %s:%d: %m",
						GraphQLHTTPListenAddress, GraphQLHTTPPort)));

	if (listen(sock, MaxBackends) < 0)
		ereport(FATAL, (errmsg("could not listen on GraphQL HTTP socket: %m")));

	return sock;
}

static void
graphql_http_serve_forever(pgsocket server_sock)
{
	for (;;)
	{
		int			rc;
		ClientSocket client_sock;

		CHECK_FOR_INTERRUPTS();

		rc = WaitLatchOrSocket(MyLatch,
							   WL_LATCH_SET | WL_SOCKET_ACCEPT | WL_EXIT_ON_PM_DEATH,
							   server_sock,
							   -1,
							   GraphQLHTTPWaitEvent);
		if (rc & WL_LATCH_SET)
		{
			ResetLatch(MyLatch);
			CHECK_FOR_INTERRUPTS();
		}

		if (!(rc & WL_SOCKET_ACCEPT))
			continue;

		if (AcceptConnection(server_sock, &client_sock) != STATUS_OK)
			continue;

		graphql_http_handle_client(client_sock.sock);
		if (closesocket(client_sock.sock) != 0)
			ereport(LOG,
					(errmsg("could not close GraphQL HTTP client socket: %m")));
	}
}

static void
graphql_http_handle_client(pgsocket client_sock)
{
	StringInfoData request;
	char	   *path = NULL;
	char	   *query = NULL;
	char	   *operation_name = NULL;
	char	   *variables_json = NULL;
	char	   *role_name = NULL;
	char	   *payload = NULL;
	char	   *error_message = NULL;
	int			status_code = 200;

	CHECK_FOR_INTERRUPTS();
	initStringInfo(&request);
	if (!graphql_http_read_request(client_sock, &request))
	{
		graphql_http_send_response(client_sock, 400,
								   "{\"errors\":[{\"message\":\"invalid or oversized HTTP request\"}]}");
		pfree(request.data);
		return;
	}

	if (!graphql_http_extract_request(request.data, &path, &query,
									  &operation_name, &variables_json, &role_name,
									  &error_message))
	{
		payload = graphql_http_build_error(error_message);
		graphql_http_send_response(client_sock, 400, payload);
		pfree(request.data);
		return;
	}

	if (strcmp(path, GRAPHQL_HTTP_PATH) != 0 &&
		strcmp(path, GRAPHQL_HTTP_ALT_PATH) != 0)
	{
		graphql_http_send_response(client_sock, 404,
								   "{\"errors\":[{\"message\":\"unknown GraphQL path\"}]}");
		pfree(request.data);
		return;
	}

	if (!graphql_http_execute(query, operation_name, variables_json, role_name,
							  &payload, &status_code, &error_message))
	{
		payload = graphql_http_build_error(error_message);
		graphql_http_send_response(client_sock, status_code, payload);
		pfree(request.data);
		return;
	}

	graphql_http_send_response(client_sock, status_code, payload);
	pfree(request.data);
}

static bool
graphql_http_read_request(pgsocket client_sock, StringInfo request)
{
	char		buf[8192];
	ssize_t		nread;
	char	   *headers_end;
	char	   *content_length_value = NULL;
	long		content_length = 0;
	long		waited_ms = 0;

	for (;;)
	{
		if (!graphql_http_wait_socket(client_sock, WL_SOCKET_READABLE,
									  GRAPHQL_HTTP_IO_WAIT_MS))
		{
			waited_ms += GRAPHQL_HTTP_IO_WAIT_MS;
			if (waited_ms > GRAPHQL_HTTP_REQUEST_TIMEOUT_MS)
				return false;
			continue;
		}

		nread = recv(client_sock, buf, sizeof(buf), 0);
		if (nread <= 0)
			return false;

		appendBinaryStringInfo(request, buf, nread);
		if (request->len > GRAPHQL_HTTP_MAX_REQUEST_BYTES)
			return false;

		headers_end = strstr(request->data, "\r\n\r\n");
		if (headers_end == NULL)
			continue;

		content_length_value = graphql_http_find_header(request->data, "Content-Length");
		if (content_length_value != NULL)
			content_length = strtol(content_length_value, NULL, 10);

		if (content_length < 0 ||
			content_length > GRAPHQL_HTTP_MAX_REQUEST_BYTES)
			return false;

		if ((request->len - ((headers_end + 4) - request->data)) >= content_length)
			return true;
	}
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
	StringInfoData prefix;
	const char *match;

	initStringInfo(&prefix);
	appendStringInfo(&prefix, "\r\n%s:", name);

	match = strstr(headers, prefix.data);
	if (match != NULL)
	{
		const char *value;
		const char *line_end;

		value = match + strlen(prefix.data);
		while (*value == ' ' || *value == '\t')
			value++;

		line_end = strstr(value, "\r\n");
		if (line_end != NULL)
			return pnstrdup(value, line_end - value);
	}

	if (pg_strncasecmp(headers, name, strlen(name)) == 0 &&
		headers[strlen(name)] == ':')
	{
		const char *value = headers + strlen(name) + 1;
		const char *line_end = strstr(value, "\r\n");

		while (*value == ' ' || *value == '\t')
			value++;
		if (line_end != NULL)
			return pnstrdup(value, line_end - value);
	}

	return NULL;
}

static bool
graphql_http_execute(const char *query,
					 const char *operation_name,
					 const char *variables_json,
					 const char *role_name,
					 char **payload,
					 int *status_code,
					 char **error_message)
{
	MemoryContext mcxt;
	Jsonb	   *result = NULL;
	Oid			roleid = GetUserId();
	Oid			saved_userid;
	int			saved_sec_context;
	volatile Oid save_userid;
	volatile int save_sec_context;
	volatile bool switched_role = false;
	bool		had_exception = false;
	bool		succeeded = false;

	mcxt = AllocSetContextCreate(CurrentMemoryContext,
								 "GraphQL HTTP request",
								 ALLOCSET_DEFAULT_SIZES);

	StartTransactionCommand();
	PushCopiedSnapshot(GetTransactionSnapshot());

	if (role_name != NULL && *role_name != '\0')
	{
		roleid = get_role_oid(role_name, true);
		if (!OidIsValid(roleid))
		{
			*status_code = 400;
			*error_message = psprintf("unknown role \"%s\"", role_name);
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
			*payload = graphql_http_build_success(result);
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
			*error_message = pstrdup(edata->message ? edata->message : "GraphQL execution failed");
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
graphql_http_send_response(pgsocket client_sock, int status_code, const char *body)
{
	StringInfoData response;
	bool		wrote = false;

	initStringInfo(&response);
	appendStringInfo(&response,
					 "HTTP/1.1 %d %s\r\n"
					 "Content-Type: application/json\r\n"
					 "Content-Length: %zu\r\n"
					 "Connection: close\r\n"
					 "\r\n"
					 "%s",
					 status_code,
					 graphql_http_status_text(status_code),
					 strlen(body),
					 body);
	wrote = graphql_http_send_all(client_sock, response.data, response.len);
	graphql_http_finish_client(client_sock);
	if (!wrote)
		ereport(LOG,
				(errmsg("could not fully write GraphQL HTTP response before closing client socket")));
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
		case 400:
			return "Bad Request";
		case 404:
			return "Not Found";
		default:
			return "Internal Server Error";
	}
}
