#include <libssh/libssh.h>
#include <libssh/server.h>
#include <libssh/callbacks.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <sys/wait.h>
#include <stdio.h>
#include <event2/event.h>
#include <arpa/inet.h>
#include <time.h>

#include "tmate.h"

static void on_keepalive_timer(evutil_socket_t fd, short what, void *arg);

void start_keepalive_timer(struct tmate_ssh_client *client, int timeout_ms)
{
	struct timeval tv;
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000)*1000;

	client->keepalive_interval_ms = timeout_ms;

	/*
	 * tmux 3.6a / libevent2: ev_keepalive_timer is a pointer.
	 * Allocate with evtimer_new if needed, else reassign.
	 */
	if (client->ev_keepalive_timer == NULL)
		client->ev_keepalive_timer = evtimer_new(
			tmate_session->ev_base, on_keepalive_timer, client);
	else
		evtimer_assign(client->ev_keepalive_timer,
			       tmate_session->ev_base,
			       on_keepalive_timer, client);
	evtimer_add(client->ev_keepalive_timer, &tv);
}

/*
 * In blocking mode libssh waits for the answer, freezing the whole session for
 * up to the SSH timeout when the peer is gone. Don't wait: the answer is
 * handled by the event loop. libssh only notices that answer on the next call,
 * which then sends nothing, so call twice: the first call clears an answered
 * request, the second sends the new one. If the first call already sent it, or
 * the previous one is still unanswered, the second does nothing.
 */
static void send_keepalive(ssh_session session)
{
	int blocking = ssh_is_blocking(session);

	ssh_set_blocking(session, 0);
	ssh_send_keepalive(session);
	ssh_send_keepalive(session);
	ssh_set_blocking(session, blocking);
}

static void on_keepalive_timer(__unused evutil_socket_t fd,
			       __unused short what, void *arg)
{
	struct tmate_ssh_client *client = arg;

	/*
	 * libssh 0.8.4, 0.8.5, and 0.8.6 can't handle the response of the
	 * keepalives due to packet filtering.
	 */

	if (ssh_version(SSH_VERSION_INT(0,8,4)) && !ssh_version(SSH_VERSION_INT(0,8,7)))
		return;

	/*
	 * ssh_send_keepalive() cannot report a dead peer: it returns SSH_OK
	 * whatever happens, and sends nothing while an earlier request is
	 * unanswered. Count the packets we receive instead. Any packet proves
	 * the peer is alive, and a live peer always answers the keepalive.
	 */
	if (client->ssh_counter.in_packets != client->keepalive_last_packets) {
		client->keepalive_last_packets = client->ssh_counter.in_packets;
		client->keepalive_missed = 0;
	} else if (++client->keepalive_missed >= TMATE_SSH_KEEPALIVE_MAX_MISSED) {
		tmate_info("SSH peer silent for %d keepalive intervals of %ds, "
			   "terminating session", client->keepalive_missed,
			   client->keepalive_interval_ms / 1000);
		request_server_termination();
		return;
	}

	send_keepalive(client->session);

	start_keepalive_timer(client, client->keepalive_interval_ms);
}
