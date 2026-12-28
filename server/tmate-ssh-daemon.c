#include <sys/stat.h>
#include <sys/un.h>
#include <sys/file.h>
#include "tmate.h"
#include "tmate-resume.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>

struct tmate_session _tmate_session, *tmate_session = &_tmate_session;
static volatile sig_atomic_t crash_cleanup;

static void on_daemon_decoder_read(void *userdata, struct tmate_unpacker *uk)
{
	struct tmate_session *session = userdata;
	tmate_dispatch_daemon_message(session, uk);
	tmate_send_websocket_daemon_msg(session, uk);
}

static int on_ssh_channel_read(__unused ssh_session _session,
			       __unused ssh_channel channel,
			       void *_data, uint32_t total_len,
			       __unused int is_stderr, void *userdata)
{
	struct tmate_session *session = userdata;
	char *data = _data;
	size_t written = 0;
	char *buf;
	size_t len;

	/* Track PTY activity for idle timeout */
	session->last_pty_activity = time(NULL);

	while (total_len) {
		tmate_decoder_get_buffer(&session->daemon_decoder, &buf, &len);

		if (len == 0)
			tmate_fatal("No more room in client decoder. Message too big?");

		if (len > total_len)
			len = total_len;

		memcpy(buf, data, len);

		tmate_decoder_commit(&session->daemon_decoder, len);

		total_len -= len;
		written += len;
		data += len;
	}

	return written;
}

/*
 * Backpressure retry timer.  When ssh_channel_write() fails but the
 * connection is alive, retry after a short delay instead of spinning
 * the CPU with immediate event_active() calls.
 */
#define BACKPRESSURE_RETRY_MS 1

/*
 * SSH relay buffer watermark.  When the daemon_encoder buffer exceeds
 * this, the SSH viewer can't keep up.  Unlike SSE, we don't drop SSH
 * frames — data integrity matters.  Instead we log warnings and let
 * the backpressure retry handle it.  If the buffer grows to 10x this
 * limit, disconnect the slow viewer to protect the server.
 */
#define SSH_RELAY_BUFFER_WATERMARK (2 * 1024 * 1024)   /* 2 MB */
#define SSH_RELAY_BUFFER_HOPELESS  (20 * 1024 * 1024)  /* 20 MB */

static void on_backpressure_retry(__unused evutil_socket_t fd,
				  __unused short what, void *arg)
{
	struct tmate_session *session = arg;
	struct tmate_encoder *enc = &session->daemon_encoder;

	/* Re-trigger the encoder's flush via event_active so the
	 * normal on_encoder_buffer_ready path runs. */
	if (!enc->ev_active) {
		event_active(enc->ev_buffer, EV_READ, 0);
		enc->ev_active = true;
	}
}

static void on_daemon_encoder_write(void *userdata, struct evbuffer *buffer)
{
	struct tmate_session *session = userdata;
	ssize_t len, written;
	unsigned char *buf;

	/* Safety check: if buffer is hopelessly large, the SSH viewer
	 * is dead or impossibly slow — disconnect to protect server. */
	len = evbuffer_get_length(buffer);
	if (len > SSH_RELAY_BUFFER_HOPELESS) {
		tmate_info("SSH relay buffer at %zdMB — viewer too slow, "
			   "terminating session", len / (1024 * 1024));
		request_server_termination();
		return;
	}
	if (len > SSH_RELAY_BUFFER_WATERMARK) {
		tmate_debug("SSH relay buffer at %zdKB (backpressure)",
			    len / 1024);
	}

	for(;;) {
		len = evbuffer_get_length(buffer);
		if (!len)
			break;

		buf = evbuffer_pullup(buffer, -1);

		written = ssh_channel_write(session->ssh_client.channel, buf, len);
		if (written <= 0) {
			if (!ssh_is_connected(session->ssh_client.session)) {
				tmate_info("daemon_encoder_write: connection "
					   "lost (%zd bytes buffered)",
					   len);
				request_server_termination();
			} else {
				tmate_debug("daemon_encoder_write: backpressure "
					    "(%zd bytes buffered), will retry",
					    len);
				/* Retry after delay instead of spinning CPU */
				if (!session->ev_backpressure) {
					session->ev_backpressure =
					    evtimer_new(session->ev_base,
							on_backpressure_retry,
							session);
				}
				struct timeval tv = { 0,
				    BACKPRESSURE_RETRY_MS * 1000 };
				evtimer_add(session->ev_backpressure, &tv);
			}
			break;
		}
		evbuffer_drain(buffer, written);
	}
}

/* Refusal runs after the channel callback, allowing complete notices to flush.
 * A dead/slow peer cannot keep this pre-sharing session alive indefinitely. */
static void update_refusal_close(__unused evutil_socket_t fd, __unused short events, void *arg)
{
	struct tmate_session *s = arg;
	struct timeval tv = {0, 10000};
	if (evbuffer_get_length(s->daemon_encoder.buffer) && ++s->update_close_ticks < 500) {
		evtimer_add(s->ev_update_close, &tv); return;
	}
	if (s->ssh_client.session != NULL && ssh_is_connected(s->ssh_client.session)) {
		ssh_blocking_flush(s->ssh_client.session, 1000);
		ssh_channel_send_eof(s->ssh_client.channel);
		ssh_channel_close(s->ssh_client.channel);
		ssh_blocking_flush(s->ssh_client.session, 1000);
	}
	request_server_termination();
}
void tmate_refuse_client(struct tmate_session *s, const char *message)
{
	struct timeval tv = {0, 10000};
	if (s->update_required) return;
	s->update_required = true;
	tmate_info("Refusing client: %s", message);
	tmate_notify("%s", message);
	tmate_set_env("tmtv_update_required", message);
	s->ev_update_close = evtimer_new(s->ev_base, update_refusal_close, s);
	if (s->ev_update_close == NULL) tmate_fatal("Cannot create refusal timer");
	evtimer_add(s->ev_update_close, &tv);
}

static void tmate_daemon_init(struct tmate_session *session)
{
	struct tmate_ssh_client *client = &session->ssh_client;

	memset(&client->channel_cb, 0, sizeof(client->channel_cb));
	ssh_callbacks_init(&client->channel_cb);
	client->channel_cb.userdata = session;
	client->channel_cb.channel_data_function = on_ssh_channel_read;
	ssh_set_channel_callbacks(client->channel, &client->channel_cb);

	tmate_encoder_init(&session->daemon_encoder, on_daemon_encoder_write, session);
	tmate_decoder_init(&session->daemon_decoder, on_daemon_decoder_read, session);

	/* Input socket defaults: disabled, mirror on (keys go to both PTY and socket) */
	session->input_mode_enabled = false;
	session->input_mirror = true;
	session->next_viewer_id = 0;

	tmate_init_websocket(session);
}

static void handle_sigterm(__unused int sig)
{
	request_server_termination();
}

static void cleanup_session_files(void)
{
	struct tmate_session *s = tmate_session;
	int dirfd = s->sessions_dir_fd;

	/* Kill virtual PTY client if running (async-signal-safe: kill only) */
	if (s->vpty_child_pid > 0)
		kill(s->vpty_child_pid, SIGTERM);

	if (dirfd < 0)
		return;

	if (s->session_token)
		unlinkat(dirfd, s->session_token, 0);
	/* A replacement daemon may already own these aliases. Crash cleanup
	 * leaves stale aliases for reclamation rather than taking a lock in a
	 * signal handler (which could interrupt our own critical section). */
	if (!crash_cleanup && flock(dirfd, LOCK_EX) == 0) {
		tmtv_alias_remove_owned(dirfd, s->session_token_ro, s->session_token);
		tmtv_alias_remove_owned(dirfd, s->session_token_named, s->session_token);
		tmtv_alias_remove_owned(dirfd, s->session_token_rw_named, s->session_token);
		tmtv_alias_remove_owned(dirfd, s->session_token_stable, s->session_token);
		tmtv_alias_remove_owned(dirfd, s->session_token_stable_ro, s->session_token);
		flock(dirfd, LOCK_UN);
	}

	/* Clean up the per-session jail socket hard-link.
	 * The path is relative to the jail root, but we can unlink via
	 * the real filesystem path since cleanup runs before exit.
	 * Note: unlink() is async-signal-safe. */
	if (s->jail_sock_name) {
		/* jail_sock_name is "/tmux-<token>.sock" — prepend jail dir
		 * for the unlink.  We do this in-place since we're exiting. */
		char path[128];
		int n = snprintf(path, sizeof(path), TMATE_WORKDIR "/jail%s",
				 s->jail_sock_name);
		if (n > 0 && (size_t)n < sizeof(path))
			unlink(path);
	}
}

/*
 * Crash handler for child (session) processes.
 * Do not acquire alias locks from a signal handler.
 */
static void handle_crash_cleanup(int sig)
{
	crash_cleanup = 1;
	cleanup_session_files();

	/* Re-raise with default handler to get proper exit status */
	signal(sig, SIG_DFL);
	raise(sig);
}

/* We skip letters that are hard to distinguish when reading */
static char rand_tmate_token_digits[] = "abcdefghjkmnpqrstuvwxyz"
				        "ABCDEFGHJKLMNPQRSTUVWXYZ"
				        "23456789";

#define NUM_DIGITS (sizeof(rand_tmate_token_digits) - 1)

static char *get_random_token(void)
{
	struct random_stream rs;
	char *token = xmalloc(TMATE_TOKEN_LEN + 1);
	int i;
	unsigned char c;

	random_stream_init(&rs);

	for (i = 0; i < TMATE_TOKEN_LEN; i++) {
		do {
			c = *random_stream_get(&rs, 1);
		} while (c >= NUM_DIGITS);

		token[i] = rand_tmate_token_digits[c];
	}

	token[i] = 0;

	return token;
}

static void create_session_ro_symlink(struct tmate_session *session)
{
	char *tmp, *token, *session_ro_path;

#ifdef DEVENV
	tmp = xstrdup("READONLYTOKENFORDEVENV000");
#else
	tmp = get_random_token();
#endif
	xasprintf(&token, "ro-%s", tmp);
	free(tmp);

	session->session_token_ro = token;

	xasprintf(&session_ro_path, TMATE_WORKDIR "/sessions/%s",
		  session->session_token_ro);

	unlink(session_ro_path);
	if (symlink(session->session_token, session_ro_path) < 0)
		tmate_fatal("Cannot create read-only symlink");
	free(session_ro_path);
}

/*
 * Idle timeout / max lifetime timer.
 * Runs every 30s in the daemon event loop and terminates the session if:
 *  - idle_timeout > 0 and no PTY data for that many seconds with no viewers
 *  - max_lifetime > 0 and the session has been alive for that many seconds
 */
#define IDLE_CHECK_INTERVAL_SEC 30

static int count_all_viewers(struct tmate_session *session)
{
	int ssh_rw = 0, ssh_ro = 0, web = 0;
	struct client *c;
	struct ws_client *wc;

	TAILQ_FOREACH(c, &clients, entry) {
		if (!(c->flags & CLIENT_IDENTIFIED))
			continue;
		/* Exclude the virtual PTY client from viewer counts */
		if (session->vpty_active &&
		    c->pid == session->vpty_child_pid)
			continue;
		if (c->flags & CLIENT_READONLY)
			ssh_ro++;
		else
			ssh_rw++;
	}

	if (tmate_has_websocket()) {
		TAILQ_FOREACH(wc, &session->ws_clients, entry) {
			if (wc->handshake_done && !wc->is_post)
				web++;
		}
	}

	return ssh_rw + ssh_ro + web;
}

static void on_idle_timer(__unused evutil_socket_t fd,
			  __unused short what, void *arg)
{
	struct tmate_session *session = arg;
	time_t now = time(NULL);
	int max_lifetime = tmate_settings->max_lifetime;
	int idle_timeout = tmate_settings->idle_timeout;

	/* Check per-session TTL first (client-controlled) */
	if (session->link_ttl > 0 &&
	    now - session->session_start >= session->link_ttl) {
		tmate_info("Session TTL expired (%d seconds)",
			   session->link_ttl);
		tmate_notify("Session expired (TTL: %ds)",
			     session->link_ttl);
		tmate_send_fin_to_ws_clients(session);
		request_server_termination();
		return;
	}

	/* Check max lifetime (server-controlled) */
	if (max_lifetime > 0 &&
	    now - session->session_start >= max_lifetime) {
		tmate_info("Session exceeded max lifetime (%ds), terminating",
			   max_lifetime);
		tmate_notify("Session ended: max lifetime (%ds) reached",
			     max_lifetime);
		tmate_send_fin_to_ws_clients(session);
		request_server_termination();
		return;
	}

	/* Check idle timeout — only when no viewers are connected */
	if (idle_timeout > 0 &&
	    now - session->last_pty_activity >= idle_timeout &&
	    count_all_viewers(session) == 0) {
		tmate_info("Session idle for %ds with no viewers, terminating",
			   idle_timeout);
		tmate_notify("Session ended: idle timeout (%ds) with no viewers",
			     idle_timeout);
		tmate_send_fin_to_ws_clients(session);
		request_server_termination();
		return;
	}
}

static void start_idle_timer_event(struct tmate_session *session)
{
	if (session->ev_idle_timer)
		return; /* already running */

	if (session->session_start == 0) {
		session->session_start = time(NULL);
		session->last_pty_activity = session->session_start;
	}

	struct timeval tv = { IDLE_CHECK_INTERVAL_SEC, 0 };
	session->ev_idle_timer = event_new(session->ev_base, -1,
					   EV_PERSIST, on_idle_timer,
					   session);
	if (session->ev_idle_timer) {
		event_add(session->ev_idle_timer, &tv);
		tmate_info("Idle timer started (idle=%ds, lifetime=%ds, ttl=%ds)",
			   tmate_settings->idle_timeout,
			   tmate_settings->max_lifetime,
			   session->link_ttl);
	}
}

static void setup_idle_timer(struct tmate_session *session)
{
	if (tmate_settings->idle_timeout <= 0 &&
	    tmate_settings->max_lifetime <= 0)
		return;

	session->session_start = time(NULL);
	session->last_pty_activity = session->session_start;

	start_idle_timer_event(session);
}

/*
 * Ensure the idle timer is running. Called when per-session TTL
 * is set after session creation (the timer may not have been
 * started if the server has no global idle_timeout/max_lifetime).
 */
void tmate_ensure_idle_timer(struct tmate_session *session)
{
	start_idle_timer_event(session);
}

extern int server_fd;

/*
 * Register session tokens with the main process via the IPC socketpair.
 * The main process uses these to route incoming SSE connections.
 */
static void register_tokens_with_main(struct tmate_session *session)
{
	char msg[512];
	int n;

	if (session->ipc_fd < 0)
		return;

	n = snprintf(msg, sizeof(msg), "%s %s",
		     SSE_IPC_MSG_REGISTER, session->session_token);

	if (session->session_token_ro)
		n += snprintf(msg + n, sizeof(msg) - n, " %s",
			      session->session_token_ro);

	/* Named tokens are registered later via tmate_register_session_name */

	sse_ipc_send_msg(session->ipc_fd, msg);
	tmate_info("Registered tokens with main process via IPC");
}

void tmate_spawn_daemon(struct tmate_session *session)
{
	struct tmate_ssh_client *client = &session->ssh_client;
	char *token;
	char *cause = NULL;
	int fd;

#ifdef DEVENV
	token = xstrdup("SUPERSECURETOKENFORDEVENV");
#else
	token = get_random_token();
#endif

	set_session_token(session, token);
	free(token);

	tmate_info("Spawning daemon ip=%s", client->ip_address);

	/*
	 * tmux 3.6a: server_create_socket(flags, &cause)
	 * Returns fd or -1.
	 */
	fd = server_create_socket(0, &cause);
	if (fd < 0) {
		if (cause) {
			tmate_fatal("Cannot create tmux socket: %s", cause);
			free(cause);
		} else
			tmate_fatal("Cannot create tmux socket");
	}
	session->tmux_socket_fd = fd;
	server_fd = fd;

	/* Allow viewer forks (running as nobody) to connect to the socket */
	chmod(socket_path, 0777);

	create_session_ro_symlink(session);

	/*
	 * Needed to initialize the database used in tty-term.c.
	 * We won't have access to it once in the jail.
	 */
	setup_ncurse(STDOUT_FILENO, "screen-256color");

	tmate_daemon_init(session);

	/*
	 * SSE multiplexing: the main process owns port 4002 and passes
	 * accepted SSE fds to us via the IPC socketpair. We register our
	 * tokens so the main process knows how to route connections.
	 *
	 * No need to call tmate_bind_websocket_socket() — the daemon
	 * no longer binds the SSE port directly.
	 */
	register_tokens_with_main(session);

	/* Pre-create PTY pair for virtual client before entering jail.
	 * openpty() needs /dev/ptmx which is not available inside the
	 * chroot. The fds are kept open and used when the first SSE
	 * client connects. */
	if (tmate_has_websocket()) {
		int m, s;
		if (openpty(&m, &s, NULL, NULL, NULL) < 0) {
			tmate_info("vpty pre-create failed: %s", strerror(errno));
			session->vpty_master_fd = -1;
			session->vpty_slave_fd = -1;
		} else {
			session->vpty_master_fd = m;
			session->vpty_slave_fd = s;
			tmate_info("vpty PTY pair pre-created (master=%d slave=%d)", m, s);
		}
	}

	/* Prepare the jail for the virtual PTY client:
	 * 1. Hard-link the tmux socket so the child can connect
	 * 2. Make jail traversable (0711) so nobody can reach files
	 * 3. Copy terminfo so client_main() can initialize the terminal
	 *
	 * Use a per-session socket name (tmux-<token>.sock) so concurrent
	 * daemons don't clobber each other's hard-links.  All daemons
	 * share the same jail directory; a fixed name caused the second
	 * daemon's unlink+link to destroy the first daemon's link.
	 */
	if (tmate_has_websocket()) {
		char *jail_sock;
		xasprintf(&jail_sock, TMATE_WORKDIR "/jail/tmux-%s.sock",
			  session->session_token);
		unlink(jail_sock);
		if (link(socket_path, jail_sock) < 0)
			tmate_info("vpty jail link failed: %s",
				   strerror(errno));
		chmod(TMATE_WORKDIR "/jail", 0711);

		/* Save the in-jail path for sse_spawn_virtual_client().
		 * After chroot, the path becomes /tmux-<token>.sock. */
		xasprintf(&session->jail_sock_name, "/tmux-%s.sock",
			  session->session_token);
		free(jail_sock);

		/* Copy terminfo for xterm-256color into the jail.
		 * client_main() needs it for terminal initialization.
		 * Use direct syscalls instead of system() to avoid
		 * shell injection surface while running as root. */
		{
			static const struct {
				const char *dir;
				const char *src;
			} terminfos[] = {
				{ TMATE_WORKDIR "/jail/usr/share/terminfo/x",
				  "/usr/share/terminfo/x/xterm-256color" },
				{ TMATE_WORKDIR "/jail/usr/share/terminfo/s",
				  "/usr/share/terminfo/s/screen-256color" },
				{ NULL, NULL }
			};
			for (int ti = 0; terminfos[ti].dir; ti++) {
				const char *dir = terminfos[ti].dir;
				const char *src = terminfos[ti].src;
				char dst[PATH_MAX];
				const char *base;
				int sfd, dfd;
				char buf[4096];
				ssize_t n;
				size_t written;

				mkdir(TMATE_WORKDIR "/jail/usr", 0755);
				mkdir(TMATE_WORKDIR "/jail/usr/share", 0755);
				mkdir(TMATE_WORKDIR "/jail/usr/share/terminfo", 0755);
				mkdir(dir, 0755);

				base = strrchr(src, '/');
				base = base ? base + 1 : src;
				snprintf(dst, sizeof(dst), "%s/%s", dir, base);

				sfd = open(src, O_RDONLY);
				if (sfd < 0)
					continue;
				dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
				if (dfd < 0) {
					close(sfd);
					continue;
				}
				while ((n = read(sfd, buf, sizeof(buf))) > 0) {
					written = 0;
					while (written < (size_t)n) {
						ssize_t result = write(dfd, buf + written,
								       (size_t)n - written);
						if (result < 0) {
							if (errno == EINTR)
								continue;
							break;
						}
						if (result == 0)
							break;
						written += result;
					}
					if (written != (size_t)n) {
						tmate_info("terminfo copy truncated: %s", dst);
						unlink(dst);
						break;
					}
				}
				close(sfd);
				close(dfd);
			}
		}
	}

	/* Open sessions dir fd before jail for post-jail named session symlinks */
	session->sessions_dir_fd = open(TMATE_WORKDIR "/sessions",
					O_RDONLY | O_DIRECTORY);

	{
		int keep_fds[10];
		int nfds = 0;
		keep_fds[nfds++] = session->tmux_socket_fd;
		keep_fds[nfds++] = ssh_get_fd(session->ssh_client.session);
		keep_fds[nfds++] = STDERR_FILENO;
		keep_fds[nfds++] = tmate_get_urandom_fd();
		if (session->ipc_fd >= 0)
			keep_fds[nfds++] = session->ipc_fd;
		if (session->sessions_dir_fd >= 0)
			keep_fds[nfds++] = session->sessions_dir_fd;
		if (session->vpty_master_fd >= 0)
			keep_fds[nfds++] = session->vpty_master_fd;
		if (session->vpty_slave_fd >= 0)
			keep_fds[nfds++] = session->vpty_slave_fd;
		close_fds_except(keep_fds, nfds);
	}

	get_in_jail();
	atexit(cleanup_session_files);
	signal(SIGSEGV, handle_crash_cleanup);
	signal(SIGABRT, handle_crash_cleanup);

	event_reinit(session->ev_base);

	/* Re-create encoder events on the new base (old ones were
	 * orphaned by fork + event_reinit) */
	tmate_encoder_rebind(&session->daemon_encoder, session->ev_base);
	if (tmate_has_websocket())
		tmate_encoder_rebind(&session->websocket_encoder, session->ev_base);

	/* Set up IPC receiver to accept SSE fds from main process */
	tmate_setup_ipc_receiver(session);

	/* Start idle/lifetime timer if configured */
	setup_idle_timer(session);

	signal(SIGTERM, handle_sigterm);

	/*
	 * tmux 3.6a: server_start(proc, flags, base, lockfd, lockfile)
	 * We pass NULL for proc (standalone server), CLIENT_NOFORK flags,
	 * the session's event base, -1 for no lock fd, NULL for no lock file.
	 */
	server_start(NULL, CLIENT_NOFORK, session->ev_base, -1, NULL);
	/* never reached */
}

static bool is_valid_session_name(const char *name)
{
	size_t len = strlen(name);
	if (len < 3 || len > 32)
		return false;
	for (const char *c = name; *c; c++) {
		if (!isalnum((unsigned char)*c) && *c != '-')
			return false;
	}
	return true;
}

extern void tmate_send_web_url(struct tmate_session *session);

static void register_session_name_locked(struct tmate_session *session,
				 const char *name)
{
	struct stat st;
	char *rw_named, *ro_named;
	char prefix[33];
	char *ssh_conn_str;
	char *old_ro;
	char *actual_name;
	int suffix;

	if (!is_valid_session_name(name)) {
		tmate_notify("Invalid session name (3-32 alphanumeric/hyphens)");
		return;
	}

	if (session->sessions_dir_fd < 0) {
		tmate_notify("Named sessions unavailable (no sessions dir fd)");
		return;
	}

	/*
	 * Auto-increment: if "name" is taken, try "name-1", "name-2", etc.
	 * This supports multiple sessions sharing the same base name.
	 *
	 * We use symlinkat() as the authoritative check — if it returns
	 * EEXIST, we try the next suffix. This avoids TOCTOU races where
	 * two daemons both check with fstatat(), both find the name free,
	 * and then one fails on symlinkat().
	 *
	 * Before attempting creation, check if the existing symlink points
	 * to a dead socket. This handles reconnection: the first daemon's
	 * atexit cleanup hasn't run yet, but the socket is already closed.
	 * Remove stale symlinks to let the reconnecting client reclaim
	 * its name.
	 */
	actual_name = xstrdup(name);

	for (suffix = 0; suffix <= 99; suffix++) {
		if (suffix > 0) {
			free(actual_name);
			xasprintf(&actual_name, "%s-%d", name, suffix);
			if (!is_valid_session_name(actual_name)) {
				tmate_notify("Session name '%s' is too long "
					     "to auto-number", name);
				free(actual_name);
				return;
			}
		}

		/* Only a holder of the private identity may take over a live name. */
		if (session->session_token_stable &&
		    (tmtv_alias_points_to(session->sessions_dir_fd, actual_name,
			 session->resume_previous_token) ||
		     tmtv_alias_points_to(session->sessions_dir_fd, actual_name,
			 session->session_token))) {
			if (tmtv_alias_replace(session->sessions_dir_fd, actual_name,
			    session->session_token) < 0) {
				free(actual_name);
				tmate_fatal("Cannot reclaim owned session name");
			}
			break;
		}

		/* Check if existing symlink is stale (dead socket) */
		if (fstatat(session->sessions_dir_fd, actual_name, &st,
			    AT_SYMLINK_NOFOLLOW) == 0) {
			char target[TMATE_TOKEN_LEN + 1];
			ssize_t tlen = readlinkat(session->sessions_dir_fd,
						  actual_name, target,
						  sizeof(target) - 1);
			if (tlen > 0) {
				target[tlen] = '\0';
				struct stat sock_st;
				if (fstatat(session->sessions_dir_fd, target,
					    &sock_st, 0) < 0) {
					char *stale_ro;
					xasprintf(&stale_ro, "ro-%s",
						  actual_name);
					unlinkat(session->sessions_dir_fd,
						 actual_name, 0);
					unlinkat(session->sessions_dir_fd,
						 stale_ro, 0);
					free(stale_ro);
					tmate_info("Reclaimed stale session "
						   "name: %s", actual_name);
				}
			}
		}

		/* Attempt to create the web symlink atomically */
		if (symlinkat(session->session_token,
			      session->sessions_dir_fd, actual_name) == 0)
			break;  /* success — we own this name */

		if (errno != EEXIST) {
			tmate_info("Named session symlink failed: %s",
				   strerror(errno));
			tmate_notify("Named session unavailable (%s)",
				     strerror(errno));
			free(actual_name);
			return;
		}
		/* EEXIST — name is taken, try next suffix */
	}

	if (suffix > 99) {
		tmate_notify("Too many sessions with name '%s'", name);
		free(actual_name);
		return;
	}

	name = actual_name;
	xasprintf(&ro_named, "ro-%s", name);

	/* Modern hosts use a stable 128-bit capability, not a guessable PIN. */
	if (session->session_token_stable)
		snprintf(prefix, sizeof(prefix), "%s", session->session_token_stable);
	else
		snprintf(prefix, sizeof(prefix), "%05d",
		    (int)(labs(tmate_get_random_long()) % 100000));
	xasprintf(&rw_named, "%s-%s", prefix, name);

	/* Create RW symlink: <digits>-<name> -> <session_token> */
	if ((session->session_token_stable ?
	    tmtv_alias_replace(session->sessions_dir_fd, rw_named, session->session_token) :
	    symlinkat(session->session_token, session->sessions_dir_fd, rw_named)) < 0) {
		tmate_info("RW named symlink failed: %s", strerror(errno));
		unlinkat(session->sessions_dir_fd, name, 0);
		tmate_notify("Named session unavailable (%s)",
			     strerror(errno));
		free((char *)name);
		free(rw_named);
		free(ro_named);
		return;
	}

	/* Create RO symlink: ro-<name> -> <session_token> */
	if (tmtv_alias_replace(session->sessions_dir_fd, ro_named,
	    session->session_token) < 0)
		tmate_info("RO named symlink failed: %s", strerror(errno));

	/* Remove old random RO symlink */
	old_ro = (char *)session->session_token_ro;
	if (old_ro && (!session->session_token_stable_ro ||
	    strcmp(old_ro, session->session_token_stable_ro)))
		tmtv_alias_remove_owned(session->sessions_dir_fd, old_ro, session->session_token);

	/* Update session state */
	session->session_token_named = xstrdup(name);
	session->session_token_rw_named = rw_named;
	free(old_ro);
	session->session_token_ro = ro_named;

	tmate_info("Named session registered: %s -> %s",
		   name, session->obfuscated_session_token);

	/* Register named tokens with main process for SSE routing */
	if (session->ipc_fd >= 0) {
		char msg[256];
		snprintf(msg, sizeof(msg), "%s %s %s %s",
			 SSE_IPC_MSG_REGISTER, name, rw_named, ro_named);
		sse_ipc_send_msg(session->ipc_fd, msg);
	}

	tmate_set_env("tmtv_session_name", name);

	/*
	 * Only send URLs if tmate_ready() has already fired.
	 * During startup, tmate_ready() sends the final URLs
	 * after all config is processed. At runtime, we need
	 * to notify the client of the new URLs immediately.
	 */
	if (session->urls_sent) {
		ssh_conn_str = get_ssh_conn_string(rw_named);
		tmate_notify("ssh session: %s", ssh_conn_str);
		tmate_set_env("tmtv_ssh", ssh_conn_str);
		free(ssh_conn_str);

		ssh_conn_str = get_ssh_conn_string(ro_named);
		tmate_notify("ssh session read only: %s", ssh_conn_str);
		tmate_set_env("tmtv_ssh_ro", ssh_conn_str);
		free(ssh_conn_str);

		tmate_send_web_url(session);
	}

	free(actual_name);
}

void tmate_register_session_name(struct tmate_session *session, const char *name)
{
	if (session->awaiting_identity) {
		free(session->identity_pending_name);
		session->identity_pending_name = xstrdup(name);
		return;
	}
	if (session->sessions_dir_fd < 0 ||
	    flock(session->sessions_dir_fd, LOCK_EX) < 0) {
		tmate_notify("Named sessions unavailable (cannot lock sessions directory)");
		return;
	}
	register_session_name_locked(session, name);
	flock(session->sessions_dir_fd, LOCK_UN);
}

void tmate_register_session_identity(struct tmate_session *session, const char *secret)
{
	char rw[33], ro[36], msg[128];
	int dirfd = session->sessions_dir_fd;
	ssize_t n;

	if (!session->awaiting_identity || session->session_token_stable ||
	    session->urls_sent || tmtv_resume_tokens(secret, rw, ro) < 0)
		tmate_fatal("Invalid session identity handshake");
	if (dirfd < 0 || flock(dirfd, LOCK_EX) < 0)
		tmate_fatal("Cannot lock session identity directory");
	n = readlinkat(dirfd, rw, session->resume_previous_token,
	    sizeof(session->resume_previous_token));
	if (n == TMATE_TOKEN_LEN)
		session->resume_previous_token[n] = '\0';
	else
		session->resume_previous_token[0] = '\0';
	session->session_token_stable = xstrdup(rw);
	session->session_token_stable_ro = xstrdup(ro);
	if (tmtv_alias_replace(dirfd, rw, session->session_token) < 0 ||
	    tmtv_alias_replace(dirfd, ro, session->session_token) < 0)
		tmate_fatal("Cannot install session identity aliases");
	tmtv_alias_remove_owned(dirfd, session->session_token_ro, session->session_token);
	free((char *)session->session_token_ro);
	session->session_token_ro = xstrdup(ro);
	session->awaiting_identity = false;
	/* Keep identity and named handover in one critical section. */
	if (session->identity_pending_name) {
		register_session_name_locked(session, session->identity_pending_name);
		free(session->identity_pending_name);
		session->identity_pending_name = NULL;
	}
	flock(dirfd, LOCK_UN);
	if (session->ipc_fd >= 0) {
		snprintf(msg, sizeof(msg), "%s %s %s", SSE_IPC_MSG_REGISTER, rw, ro);
		sse_ipc_send_msg(session->ipc_fd, msg);
	}
}

static void handle_session_name_options(const char *name,
					__unused const char *val)
{
	/* Named sessions via set-option are handled through tmate_set_val
	 * transport (session_name key in tmate_set). This handler is only
	 * for the server-side set-option path which doesn't apply. */
	(void)name;
}

extern void tmate_disconnect_ws_clients(struct tmate_session *session);

static void handle_web_sharing_option(const char *name, const char *val)
{
	if (strcmp(name, "tmtv-web-sharing") != 0)
		return;

	bool enabled = val && (!strcmp(val, "on") || !strcmp(val, "1"));
	tmate_session->web_sharing_enabled = enabled;
	tmate_info("Web sharing toggled: %s", enabled ? "on" : "off");
	if (enabled) {
		if (tmate_session->urls_sent)
			tmate_send_web_url(tmate_session);
	} else {
		tmate_notify("Web sharing disabled");
		tmate_disconnect_ws_clients(tmate_session);
	}
}

static void handle_web_input_option(const char *name, const char *val)
{
	if (strcmp(name, "tmtv-web-input") != 0)
		return;

	bool enabled = val && (!strcmp(val, "on") || !strcmp(val, "1"));
	tmate_session->web_input_enabled = enabled;
	tmate_info("Web input toggled: %s", enabled ? "on" : "off");
	if (enabled)
		tmate_notify("Web input enabled — RW web viewers can type");
	else
		tmate_notify("Web input disabled");
}

static void handle_link_ttl_option(const char *name, const char *val)
{
	if (strcmp(name, "tmtv-link-ttl") != 0)
		return;

	int ttl = val ? atoi(val) : 0;
	tmate_session->link_ttl = ttl > 0 ? ttl : 0;
	if (ttl > 0) {
		tmate_info("Session TTL set via set-option: %d seconds", ttl);
		tmate_ensure_idle_timer(tmate_session);
	} else {
		tmate_info("Session TTL cleared via set-option");
	}
}

void tmate_hook_set_option(const char *name, const char *val)
{
	tmate_hook_set_option_auth(name, val);
	handle_session_name_options(name, val);
	handle_web_sharing_option(name, val);
	handle_web_input_option(name, val);
	handle_link_ttl_option(name, val);
}
