#ifndef TMATE_SERVER_H
#define TMATE_SERVER_H

#include <sys/types.h>
#include <msgpack.h>
#include <libssh/libssh.h>
#include <libssh/callbacks.h>
#include <event2/event.h>
#include <event2/bufferevent.h>
#include <event2/buffer.h>
#include <event2/listener.h>
#include <time.h>

#include "tmux.h"

struct tmate_session;

/* Logging — use tmux 3.6a log_debug, but ensure fatal messages hit stderr */

#define tmate_debug(...) log_debug(__VA_ARGS__)
#define tmate_info(fmt, ...) do { \
	fprintf(stderr, fmt "\n", ##__VA_ARGS__); \
	log_debug(fmt, ##__VA_ARGS__); \
} while (0)
#define tmate_fatal(fmt, ...) do { \
	fprintf(stderr, "fatal: " fmt "\n", ##__VA_ARGS__); \
	fatalx(fmt, ##__VA_ARGS__); \
} while (0)
#define tmate_fatal_quiet(...)  ({tmate_debug(__VA_ARGS__); exit(1);})

/* tmate-auth-keys.c */
extern void tmate_hook_set_option_auth(const char *name, const char *val);
extern bool tmate_allow_auth(const char *pubkey);
extern bool would_tmate_session_allow_auth(const char *token, const char *pubkey);
extern bool would_tmate_session_allow_password(const char *token, const char *password);
extern bool tmate_session_requires_password(const char *token);
extern bool tmate_check_session_password(const char *password);
extern bool tmate_has_session_password(void);
extern int get_num_authorized_keys(ssh_key *keys);

/* tmate-msgpack.c */

typedef void tmate_encoder_write_cb(void *userdata, struct evbuffer *buffer);

struct tmate_encoder {
	msgpack_packer pk;
	int mpac_version;
	tmate_encoder_write_cb *ready_callback;
	void *userdata;
	struct evbuffer *buffer;
	struct event *ev_buffer;	/* libevent2: heap-allocated */
	bool ev_active;
};

extern void tmate_encoder_init(struct tmate_encoder *encoder,
			       tmate_encoder_write_cb *callback,
			       void *userdata);
extern void tmate_encoder_rebind(struct tmate_encoder *encoder,
				 struct event_base *base);

/* These functions deal with dual v4/v5 support through mpac_version */
extern void msgpack_pack_string(msgpack_packer *pk, const char *str);
extern void msgpack_pack_boolean(msgpack_packer *pk, bool value);
extern int _msgpack_pack_object(msgpack_packer *pk, msgpack_object d);
#define msgpack_pack_object _msgpack_pack_object

#define _pack(enc, what, ...) msgpack_pack_##what(&(enc)->pk, ##__VA_ARGS__)

struct tmate_unpacker;
struct tmate_decoder;
typedef void tmate_decoder_reader(void *userdata, struct tmate_unpacker *uk);

struct tmate_decoder {
	struct msgpack_unpacker unpacker;
	tmate_decoder_reader *reader;
	void *userdata;
};

extern void tmate_decoder_init(struct tmate_decoder *decoder, tmate_decoder_reader *reader, void *userdata);
extern void tmate_decoder_get_buffer(struct tmate_decoder *decoder, char **buf, size_t *len);
extern void tmate_decoder_commit(struct tmate_decoder *decoder, size_t len);

struct tmate_unpacker {
	int argc;
	msgpack_object *argv;
};

extern void init_unpacker(struct tmate_unpacker *uk, msgpack_object obj);
extern void tmate_decoder_error(void);
extern int64_t unpack_int(struct tmate_unpacker *uk);
extern bool unpack_bool(struct tmate_unpacker *uk);
extern void unpack_buffer(struct tmate_unpacker *uk, const char **buf, size_t *len);
extern char *unpack_string(struct tmate_unpacker *uk);
extern void unpack_array(struct tmate_unpacker *uk, struct tmate_unpacker *nested);
extern msgpack_object_type unpack_peek_type(struct tmate_unpacker *uk);

#define unpack_each(nested_uk, tmp_uk, uk)						\
	for (unpack_array(uk, tmp_uk);							\
	     (tmp_uk)->argc > 0 && (init_unpacker(nested_uk, (tmp_uk)->argv[0]), 1);	\
	     (tmp_uk)->argv++, (tmp_uk)->argc--)

/* tmate-protocol.h — protocol version and message types */
#include "tmate-protocol.h"

void tmate_refuse_client(struct tmate_session *, const char *);

/* tmate-daemon-encoder.c */

extern void printflike(1, 2) tmate_notify(const char *fmt, ...);
extern void printflike(2, 3) tmate_notify_later(int timeout, const char *fmt, ...);

extern void tmate_client_resize(u_int sx, u_int sy);
extern void tmate_client_legacy_pane_key(int pane_id, int key);
extern void tmate_client_pane_key(int pane_id, key_code key);
extern void tmate_client_cmd_str(int client_id, const char *cmd);
extern void tmate_client_cmd_args(int client_id, int argc, const char **argv);
extern void tmate_client_cmd(int client_id, struct cmd *cmd);
extern void tmate_client_set_active_pane(int client_id, int win_idx, int pane_id);
extern int tmate_should_exec_cmd_locally(const struct cmd_entry *cmd);
extern void tmate_set_env(const char *name, const char *value);
extern void tmate_format(struct format_tree *ft);
extern void tmate_send_client_ready(void);
extern void tmate_send_mc_obj(msgpack_object *obj);

/* tmate-daemon-encoder.c — shared clipboard (Phase 2: viewer -> host) */
extern void tmate_send_clipboard_to_host(const char *data, size_t len);

/* tmate-daemon-encoder.c — input socket interception */
extern int tmate_intercept_input_key(int pid, key_code key);

/* tmate-daemon-encoder.c — input socket events */
extern void tmate_send_user_join(struct tmate_session *session,
				 int user_id, const char *name,
				 bool readonly, const char *type);
extern void tmate_send_user_leave(struct tmate_session *session,
				  int user_id);
extern void tmate_send_user_input(struct tmate_session *session,
				  int user_id, int pane_id, key_code key);

/* tmate-daemon-legacy.c */

extern void tmate_translate_legacy_key(int pane_id, key_code key);

/* tmate-daemon-decoder.c */

#define TMATE_HLIMIT 2000
#define TMATE_PANE_ACTIVE 1
#define TMATE_MAX_MESSAGE_SIZE (2*1024*1024)
/*
 * Hard ceiling on a single in-flight (not-yet-complete) msgpack message.
 * Above this the daemon aborts the session rather than buffer unboundedly.
 * Set far above TMATE_MAX_MESSAGE_SIZE so it never trips on real traffic.
 */
#define TMATE_MAX_INFLIGHT_MESSAGE_SIZE (8*1024*1024)
#define TMATE_MAX_PANES 1000

extern char *tmate_left_status, *tmate_right_status;
extern void tmate_dispatch_daemon_message(struct tmate_session *session,
					  struct tmate_unpacker *uk);
extern int tmtv_version_compare(const char *a, const char *b);
extern void pty_pending_replay(int pane_id);
extern void pty_pending_flush_stale(void);

/* tmate-ssh-daemon.c */

#define TMATE_KEYFRAME_INTERVAL_SEC 10
#define TMATE_KEYFRAME_MAX_SIZE (1024*1024)

extern void tmate_spawn_daemon(struct tmate_session *session);
extern void tmate_hook_set_option(const char *name, const char *val);
extern void tmate_ensure_idle_timer(struct tmate_session *session);

/* tmate-ssh-exec.c */
extern void tmate_spawn_exec(struct tmate_session *session);
extern void tmate_dump_exec_response(struct tmate_session *session,
				     int exit_code, const char *message);

/* tmate-ssh-client-pty.c */
extern void tmate_spawn_pty_client(struct tmate_session *session);
extern int tmate_validate_session_token(const char *token);

/* tmate-ssh-server.c */

#define TMATE_SSH_BANNER "tmtv"
#ifndef TMATE_SSH_KEEPALIVE_SEC
#define TMATE_SSH_KEEPALIVE_SEC 30
#endif
/* Consecutive silent intervals before a peer is considered gone. */
#define TMATE_SSH_KEEPALIVE_MAX_MISSED 3

#define TMATE_ROLE_DAEMON	1
#define TMATE_ROLE_PTY_CLIENT	2
#define TMATE_ROLE_EXEC		3

struct tmate_ssh_client;
typedef void ssh_client_latency_cb(void *userdata, int latency_ms);
extern char *get_ssh_conn_string(const char *session_token);
extern void start_keepalive_timer(struct tmate_ssh_client *client, int timeout_ms);

struct tmate_ssh_client {
	char ip_address[64];

	ssh_session session;
	ssh_channel channel;
	/*
	 * We need to store the entire callback struct because
	 * libssh stores the userdata within the cb struct...
	 */
	struct ssh_channel_callbacks_struct channel_cb;

	int role;

	char *username;
	char *pubkey;

	char *exec_command;

	struct winsize winsize_pty;

	struct event *ev_ssh;			/* libevent2: heap-allocated */

	struct event *ev_keepalive_timer;	/* libevent2: heap-allocated */
	int keepalive_interval_ms;
	int keepalive_missed;			/* silent intervals in a row */
	uint64_t keepalive_last_packets;	/* received by the last check */
	struct ssh_counter_struct ssh_counter;	/* packets seen by libssh */
};

extern void tmate_ssh_server_main(struct tmate_session *session,
				  const char *keys_dir, const char *bind_addr, int port);

/* tmate-main.c */

#ifdef DEVENV
#define TMATE_SSH_DEFAULT_PORT 2200
#else
#define TMATE_SSH_DEFAULT_PORT 2222
#endif

#define TMATE_SSH_GRACE_PERIOD 20

#define TMATE_SSH_DEFAULT_KEYS_DIR "keys"

#define TMATE_DEFAULT_WEBSOCKET_PORT 4002
#define TMATE_DEFAULT_MAX_SESSIONS  100

#define TMATE_TOKEN_LEN 16
#define TMATE_WORKDIR "/tmp/tmtv"
#define TMATE_JAIL_USER "nobody"

struct tmate_settings {
	const char *keys_dir;
	const char *authorized_keys_path;
	bool authorized_keys_only;
	int ssh_port;
	int ssh_port_advertized;
	const char *websocket_hostname;
	int websocket_port;
	int web_port;
	const char *tmate_host;
	const char *bind_addr;
	int log_level;
	bool use_proxy_protocol;
	int idle_timeout;	/* seconds, 0 = disabled */
	int max_lifetime;	/* seconds, 0 = unlimited */
	int max_sessions;	/* max concurrent sessions, 0 = default (100) */
};
extern struct tmate_settings *tmate_settings;

struct ws_client {
	struct tmate_session *session;
	struct bufferevent *bev;
	bool handshake_done;
	bool readonly;        /* true if connected via RO token */
	bool is_post;         /* true if this is a POST /input or /clipboard request */
	bool is_clipboard_post; /* true if POST /clipboard (vs /input) */
	int viewer_id;        /* unique ID for input socket events */
	time_t connect_time;  /* when handshake completed (for watermark grace) */
	TAILQ_ENTRY(ws_client) entry;
};

struct tmate_session {
	struct event_base *ev_base;
	struct tmate_ssh_client ssh_client;
	int tmux_socket_fd;

	/* only for role daemon */
	ssh_key *authorized_keys; /* array with NULL as last element */
	unsigned char *session_password_hash; /* SHA-256 hash, NULL if unset */

	const char *session_token;
	const char *session_token_stable;
	const char *session_token_stable_ro;
	char resume_previous_token[17];
	bool awaiting_identity;
	bool identity_ready_pending;
	char *identity_pending_name;
	const char *session_token_ro;
	const char *session_token_named;    /* user-chosen name, e.g. "fish" */
	const char *session_token_rw_named; /* RW symlink: "<digits>-<name>" */
	int sessions_dir_fd; /* fd to sessions dir, kept open for post-jail symlinks */
	const char *obfuscated_session_token; /* for logging purposes */

	struct tmate_encoder daemon_encoder;
	struct tmate_decoder daemon_decoder;
	struct event *ev_backpressure;	/* SSH write backpressure retry timer */
	const char *client_version;
	int client_protocol_version;
	struct event *ev_notify_timer;	/* libevent2: heap-allocated */
	bool layout_ready, layout_ready_pending, snapshot_ready, update_required;
	struct event *ev_update_close;
	u_int update_close_ticks;
	bool fin_received;

	/* websocket listener for browser viewers */
	struct tmate_encoder websocket_encoder;
	u_int websocket_sx, websocket_sy;
	TAILQ_HEAD(, ws_client) ws_clients;
	struct evconnlistener *ws_listener;
	int ws_listen_fd; /* pre-bound socket, created before jail */
	int ipc_fd;      /* child-side IPC fd for receiving SSE fds from main */
	struct event *ev_ipc; /* libevent2: monitors ipc_fd for incoming fds */
	struct event *ev_ws_snapshot; /* periodic snapshot timer */
	struct event *ev_sse_heartbeat; /* SSE keepalive timer */
	bool web_sharing_enabled; /* client-controlled web sharing toggle */
	bool web_input_enabled;   /* host-controlled web input toggle */
	time_t post_rate_window;  /* start of current rate-limit window */
	int post_rate_count;      /* POST requests in current window */
	bool urls_sent;           /* true after initial URLs sent in tmate_ready */

	/* input socket state */
	bool input_mode_enabled;     /* host requested per-user input events */
	bool input_mirror;           /* keys go to both PTY and socket (default: true) */
	int next_viewer_id;          /* monotonic counter for viewer IDs */

	/* idle / lifetime timeout (daemon role) */
	time_t last_pty_activity; /* time of last PTY data from host client */
	time_t session_start;     /* time the daemon session started */
	struct event *ev_idle_timer; /* periodic timer for idle/lifetime checks */
	int link_ttl;             /* per-session TTL in seconds, 0 = no limit */

	/* virtual PTY client for full-screen SSE streaming */
	int vpty_master_fd;
	int vpty_slave_fd;	/* pre-created before jail, used on first SSE connect */
	pid_t vpty_child_pid;
	struct event *ev_vpty_read;
	bool vpty_active;	/* true once child is running */
	char *jail_sock_name;	/* per-session jail socket name (e.g. "/tmux-AbCd1234.sock") */
	struct event *ev_vpty_resize;	/* debounce timer for vpty resize */
	u_int vpty_pending_sx;		/* pending resize dimensions */
	u_int vpty_pending_sy;

	/* only for role client-pty */
	int pty;
	struct event *ev_pty;		/* libevent2: heap-allocated */
	bool readonly;

	/* only for role-exec */
	bool response_received;
	bool response_status;
	const char *response_message;
};

extern struct tmate_session *tmate_session;
extern void tmate_get_random_bytes(void *buffer, ssize_t len);
extern long tmate_get_random_long(void);
extern void request_server_termination(void);
extern char *get_socket_path(const char *_token);
extern void set_session_token(struct tmate_session *session, const char *token);

extern void close_fds_except(int *fd_to_preserve, int num_fds);
extern void get_in_jail(void);

/* tmate-rand.c */
#define RS_BUF_SIZE 256

struct random_stream {
	char bytes[RS_BUF_SIZE];
	off_t pos;
};

extern void tmate_init_rand(void);
extern int tmate_get_urandom_fd(void);
extern void random_stream_init(struct random_stream *rs);
extern char *random_stream_get(struct random_stream *rs, size_t count);
extern void setup_ncurse(int fd, const char *name);

/* tmate-websocket.c */

extern void tmate_websocket_exec(struct tmate_session *session, const char *command);
extern void tmate_notify_client_join(struct tmate_session *s, struct client *c);
extern void tmate_notify_client_left(struct tmate_session *s, struct client *c);
extern void tmate_broadcast_viewer_count(struct tmate_session *session);
extern void sse_broadcast_screen_dump(struct tmate_session *session);
extern void tmate_send_clipboard_to_rw_web(struct tmate_session *session,
					    const char *data, size_t len);
extern void tmate_send_fin_to_ws_clients(struct tmate_session *session);

extern void tmate_send_websocket_daemon_msg(struct tmate_session *session,
					struct tmate_unpacker *uk);
extern void tmate_send_websocket_header(struct tmate_session *session);
extern void tmate_send_websocket_snapshot(unsigned int max_history);
extern void tmate_init_websocket(struct tmate_session *session);
extern void tmate_bind_websocket_socket(struct tmate_session *session);
extern void tmate_start_websocket_listener(struct tmate_session *session);
extern void tmate_websocket_accept_fd(struct tmate_session *session, int fd);
extern void tmate_setup_ipc_receiver(struct tmate_session *session);

extern void sse_spawn_virtual_client(struct tmate_session *session);
extern void sse_kill_virtual_client(struct tmate_session *session);
extern void sse_force_vpty_redraw(struct tmate_session *session);
extern void sse_vpty_resize(struct tmate_session *session, u_int sx, u_int sy);

static inline bool tmate_has_websocket(void)
{
	return tmate_settings->websocket_port > 0;
}

/* tmate-ssh-server.c — server status accessors */
extern int   tmate_server_get_active_sessions(void);
extern time_t tmate_server_get_start_time(void);

/* tmate-sse-mux.c — SSE multiplexing (main process side) */

/*
 * IPC message types between main process and daemon children.
 * Messages are sent over the Unix socketpair as newline-delimited text.
 */
#define SSE_IPC_MSG_REGISTER   "REG"   /* daemon -> main: register tokens */
#define SSE_IPC_MSG_UNREGISTER "UNREG" /* daemon -> main: unregister (cleanup) */

/*
 * Session registry: maps tokens to the IPC fd for the owning daemon.
 * Main process uses this to route incoming SSE connections.
 */
#define SSE_REGISTRY_MAX 100
#define SSE_TOKEN_MAX    96

struct sse_registry_entry {
	char token[SSE_TOKEN_MAX];
	int  ipc_fd;   /* main-side fd of the socketpair to this daemon */
	pid_t pid;     /* daemon pid, for cleanup on SIGCHLD */
};

struct sse_registry {
	struct sse_registry_entry entries[SSE_REGISTRY_MAX * 8];
	int count;
};

extern void sse_registry_init(struct sse_registry *reg);
extern void sse_registry_add(struct sse_registry *reg,
			     const char *token, int ipc_fd, pid_t pid);
extern int  sse_registry_lookup(struct sse_registry *reg, const char *token);
extern void sse_registry_remove_by_pid(struct sse_registry *reg, pid_t pid);
extern void sse_registry_remove_by_fd(struct sse_registry *reg, int ipc_fd);

/* fd passing over Unix socket (SCM_RIGHTS) */
extern int  sse_send_fd(int ipc_fd, int fd_to_pass);
extern int  sse_recv_fd(int ipc_fd);

/* IPC message helpers */
extern int  sse_ipc_send_msg(int ipc_fd, const char *msg);
extern int  sse_ipc_read_msg(int ipc_fd, char *buf, size_t len);

/* Main process SSE listener */
#define SSE_PROCESS_DONE   0   /* fd consumed (routed or closed) */
#define SSE_PROCESS_AGAIN  1   /* request line incomplete; retry when readable */

extern int  sse_bind_listener(int port);
extern int  sse_accept_nonblock(int sse_listen_fd);
extern int  sse_process_fd(int client_fd, struct sse_registry *reg);

/* tmate-debug.c */

extern void tmate_preload_trace_lib(void);
extern void tmate_print_stack_trace(void);
extern void tmate_catch_sigsegv(void);

#endif /* TMATE_SERVER_H */
