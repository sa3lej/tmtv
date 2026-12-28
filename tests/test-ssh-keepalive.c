/*
 * The relay must notice a silent SSH peer by itself: ssh_send_keepalive()
 * always reports success. Compile the production timer with a fake libssh.
 */
#include "test-harness.h"

#include "../server/tmate-ssh-latency.c"

static struct tmate_session fake_session;
struct tmate_session *tmate_session = &fake_session;

static int terminated, blocking, sent, blocked_calls;
static bool pending, answered;

const char *ssh_version(__unused int v) { return NULL; }
int ssh_is_blocking(__unused ssh_session s) { return blocking; }
void ssh_set_blocking(__unused ssh_session s, int b) { blocking = b; }

/* Same state machine as libssh's ssh_global_request(). */
int ssh_send_keepalive(__unused ssh_session s)
{
	if (blocking)
		blocked_calls++;
	if (!pending) {
		pending = true;
		answered = false;
		sent++;
	} else if (answered)
		pending = false;
	return SSH_OK;
}

void request_server_termination(void) { terminated++; }
void log_debug(__unused const char *msg, ...) { }

static struct tmate_ssh_client client;

static void reset(void)
{
	if (client.ev_keepalive_timer != NULL)
		event_free(client.ev_keepalive_timer);
	memset(&client, 0, sizeof client);
	client.keepalive_interval_ms = 30000;
	client.ssh_counter.in_packets = 12;	/* key exchange */
	terminated = sent = blocked_calls = 0;
	blocking = 1;
	pending = answered = false;
}

/* Fire the one-shot timer. */
static void tick(void)
{
	if (client.ev_keepalive_timer != NULL)
		evtimer_del(client.ev_keepalive_timer);
	on_keepalive_timer(-1, 0, &client);
}

static void answer(void)
{
	client.ssh_counter.in_packets++;
	answered = true;
}

TEST(live_peer_is_kept_and_pinged_every_interval)
{
	reset();
	for (int i = 1; i <= 1000; i++) {
		tick();
		ASSERT_EQ(sent, i);
		answer();
	}
	ASSERT_EQ(terminated, 0);
}

TEST(silent_peer_is_dropped)
{
	reset();
	tick();
	answer();
	tick();				/* answered, new request sent */
	tick();
	tick();
	ASSERT_EQ(terminated, 0);
	ASSERT(evtimer_pending(client.ev_keepalive_timer, NULL));
	tick();
	ASSERT_EQ(terminated, 1);
	ASSERT(!evtimer_pending(client.ev_keepalive_timer, NULL));
}

TEST(any_traffic_resets_the_count)
{
	reset();
	tick();
	for (int i = 0; i < 100; i++) {
		tick();
		tick();
		client.ssh_counter.in_packets++;	/* output, no answer */
		tick();
	}
	ASSERT_EQ(terminated, 0);
}

TEST(never_waits_for_the_answer)
{
	reset();
	tick();
	tick();
	ASSERT_EQ(blocked_calls, 0);
	ASSERT_EQ(blocking, 1);
}

int main(void)
{
	fake_session.ev_base = event_base_new();
	TEST_SUITE_BEGIN("SSH keepalive");
	RUN_TEST(live_peer_is_kept_and_pinged_every_interval);
	RUN_TEST(silent_peer_is_dropped);
	RUN_TEST(any_traffic_resets_the_count);
	RUN_TEST(never_waits_for_the_answer);
	TEST_SUITE_END();
}
