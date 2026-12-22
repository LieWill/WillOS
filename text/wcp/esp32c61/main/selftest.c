#include "selftest.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum { WAIT_PEERS, PROBE, REJECT, BULK, WAIT_RESULTS };
enum { PROBE_TOKEN = 1, BULK_TOKEN = 2, PROBE_SIZE = 48 };

static uint32_t peer_bit(unsigned id) { return UINT32_C(1) << id; }

static uint8_t pattern(uint8_t src, uint8_t dst, size_t offset) {
    return (uint8_t)(src * 67u + dst * 59u + offset * 31u + (offset >> 8));
}

static uint8_t next_peer(const will_wcp_selftest_t *t, unsigned after) {
    for (unsigned id = after + 1; id <= WILL_WCP_MAX_NODES; ++id)
        if (t->wanted & peer_bit(id))
            return id;
    return 0;
}

void will_wcp_selftest_fault(will_wcp_selftest_t *t, const char *reason) {
    if (!t->done) {
        t->done = true;
        printf("selftest,result,%u,FAIL,%s,phase=%u,peer=%u\n",
               t->config.local_id, reason, t->phase, t->target);
    }
}

static will_wcp_status_t open_radio(void *ctx, size_t *limit) {
    will_wcp_selftest_t *t = ctx;
    return t->radio.open(t->radio.ctx, limit);
}

static void close_radio(void *ctx) {
    will_wcp_selftest_t *t = ctx;
    t->radio.close(t->radio.ctx);
}

static bool authenticate(void *ctx, const uint8_t *key, size_t key_length,
                         const uint8_t *data, size_t length,
                         uint8_t digest[32]) {
    will_wcp_selftest_t *t = ctx;
    return t->radio.hmac(t->radio.ctx, key, key_length, data, length, digest);
}

static will_wcp_status_t send_radio(void *ctx, const uint8_t mac[6],
                                    const uint8_t *frame, size_t length) {
    will_wcp_selftest_t *t = ctx;
    will_wcp_header_t h;
    /* Drop one WCP ACK per peer. Retransmitted data must still travel over RF.
     */
    size_t header;
    if (will_wcp_inspect(frame, length, &h, &header) && h.type == WILL_WCP_ACK &&
        h.length == 1 && frame[header] == WILL_WCP_P1 &&
        !(t->dropped & peer_bit(h.dst))) {
        t->dropped |= peer_bit(h.dst);
        return WILL_WCP_OK;
    }
    return t->radio.send(t->radio.ctx, mac, frame, length);
}

bool will_wcp_selftest_configure(will_wcp_selftest_t *t,
                                 will_wcp_config_t *config) {
    if (!t || !config)
        return false;
    memset(t, 0, sizeof(*t));
    t->radio = config->transport;
    t->config.local_id = config->local_id;
    t->config.peer_count = config->peer_count;
    t->config.heartbeat_ms = config->heartbeat_ms ? config->heartbeat_ms : 1000;
    size_t peers = config->peer_count;
    if ((peers != 1 && peers != 3 && peers != 7) || !config->local_id ||
        config->local_id > WILL_WCP_MAX_NODES || !t->radio.open ||
        !t->radio.close || !t->radio.send ||
        (config->secure && !t->radio.hmac)) {
        will_wcp_selftest_fault(t, "invalid_roster");
        return false;
    }
    for (size_t i = 0; i < peers; ++i) {
        uint8_t id = config->peers[i].id;
        if (!id || id > WILL_WCP_MAX_NODES || id == config->local_id ||
            (t->wanted & peer_bit(id))) {
            will_wcp_selftest_fault(t, "invalid_roster");
            return false;
        }
        t->wanted |= peer_bit(id);
        if (id < config->local_id && id > t->bulk_source)
            t->bulk_source = id;
    }
    if (!t->bulk_source)
        for (unsigned id = 1; id <= WILL_WCP_MAX_NODES; ++id)
            if (t->wanted & peer_bit(id))
                t->bulk_source = id;
    t->bulk_target = next_peer(t, config->local_id);
    if (!t->bulk_target)
        t->bulk_target = next_peer(t, 0);
    config->transport = (will_wcp_transport_t){
        .open = open_radio,
        .close = close_radio,
        .send = send_radio,
        .hmac = authenticate,
        .ctx = t,
    };
    return true;
}

static bool validate(const will_wcp_message_t *msg, uint8_t sender,
                     uint8_t receiver) {
    size_t expected =
        msg->transaction == PROBE_TOKEN ? PROBE_SIZE : WILL_WCP_MAX_MESSAGE;
    if ((msg->transaction != PROBE_TOKEN && msg->transaction != BULK_TOKEN) ||
        msg->length != expected)
        return false;
    for (size_t i = 0; i < msg->length; ++i)
        if (msg->data[i] != pattern(sender, receiver, i))
            return false;
    return true;
}

static bool receive(will_wcp_t *wcp, const will_wcp_message_t *msg, void *ctx) {
    will_wcp_selftest_t *t = ctx;
    uint8_t local = t->config.local_id;
    if (msg->type == WILL_WCP_ECHO_REPLY) {
        if (!t->submitted || msg->peer != t->target ||
            msg->transaction != (t->phase == BULK ? BULK_TOKEN : PROBE_TOKEN) ||
            (t->phase != BULK && t->phase != PROBE))
            return false;
        if (!validate(msg, local, msg->peer) || t->replied) {
            will_wcp_selftest_fault(t, "bad_or_duplicate_reply");
            return false;
        }
        t->replied = true;
        return true;
    }

    will_wcp_node_status_t node;
    if (!validate(msg, msg->peer, local) ||
        !will_wcp_node_status(wcp, msg->peer, &node))
        return false;
    uint32_t peer = peer_bit(msg->peer);
    bool probe = msg->transaction == PROBE_TOKEN;
    if (probe) {
        if (t->seen_epoch[msg->peer] != node.epoch)
            t->dropped &= ~peer;
        if ((t->received & peer) && t->seen_epoch[msg->peer] == node.epoch) {
            will_wcp_selftest_fault(t, "duplicate_handler_execution");
            return false;
        }
        t->received |= peer;
        t->seen_epoch[msg->peer] = node.epoch;
    } else {
        if (msg->peer != t->bulk_source)
            return false;
        if (t->bulk_received && t->bulk_epoch == node.epoch) {
            will_wcp_selftest_fault(t, "duplicate_bulk_handler_execution");
            return false;
        }
        t->bulk_epoch = node.epoch;
        t->bulk_received = true;
    }

    will_wcp_options_t options = {.reliable = true,
                                  .transaction = msg->transaction,
                                  .priority =
                                      probe ? WILL_WCP_P0 : WILL_WCP_P2};
    return will_wcp_send(wcp, msg->peer, WILL_WCP_ECHO_REPLY, msg->data,
                         msg->length, &options, NULL, NULL,
                         NULL) == WILL_WCP_OK;
}

bool will_wcp_selftest_attach(will_wcp_selftest_t *t, will_wcp_t *wcp) {
    t->wcp = wcp;
    return wcp && will_wcp_register(wcp, WILL_WCP_ECHO, receive, t) &&
           will_wcp_register(wcp, WILL_WCP_ECHO_REPLY, receive, t);
}

static void sent(will_wcp_status_t status, void *ctx) {
    will_wcp_selftest_t *t = ctx;
    if (t->done)
        return;
    will_wcp_status_t expected =
        t->phase == REJECT ? WILL_WCP_REJECTED : WILL_WCP_OK;
    if (status != expected) {
        printf("selftest,delivery,%u,%u,%u\n", t->config.local_id, t->target,
               status);
        will_wcp_selftest_fault(t, "unexpected_delivery_status");
    } else {
        t->confirmed = true;
    }
}

static void watch_peers(will_wcp_selftest_t *t) {
    uint32_t online = 0;
    for (unsigned id = 1; id <= WILL_WCP_MAX_NODES; ++id) {
        will_wcp_node_status_t node;
        if (!(t->wanted & peer_bit(id)) ||
            !will_wcp_node_status(t->wcp, id, &node))
            continue;
        if (node.online)
            online |= peer_bit(id);
        if (node.epoch != t->epochs[id] ||
            !!(t->online & peer_bit(id)) != node.online) {
            printf("selftest,peer,%u,%u,%s,%" PRIu64 "\n", t->config.local_id,
                   id, node.online ? "online" : "offline", node.epoch);
            t->epochs[id] = node.epoch;
        }
    }
    t->online = online;
}

static void submit(will_wcp_selftest_t *t) {
    bool bulk = t->phase == BULK;
    size_t length = bulk ? WILL_WCP_MAX_MESSAGE : PROBE_SIZE;
    will_wcp_options_t options = {
        .priority = bulk ? WILL_WCP_P2
                         : (t->phase == REJECT ? WILL_WCP_P0 : WILL_WCP_P1),
        .reliable = true,
        .transaction = bulk ? BULK_TOKEN : PROBE_TOKEN,
    };
    for (size_t i = 0; i < length; ++i)
        t->payload[i] = pattern(t->config.local_id, t->target, i);
    will_wcp_status_t status = will_wcp_send(
        t->wcp, t->target, t->phase == REJECT ? WILL_WCP_STATUS : WILL_WCP_ECHO,
        t->payload, length, &options, sent, t, NULL);
    if (status == WILL_WCP_OK)
        t->submitted = true;
    else if (status != WILL_WCP_BUSY && status != WILL_WCP_OFFLINE)
        will_wcp_selftest_fault(t, "cannot_submit");
}

void will_wcp_selftest_tick(will_wcp_t *wcp, uint64_t now, void *ctx) {
    will_wcp_selftest_t *t = ctx;
    watch_peers(t);
    if (t->done)
        return;
    if (!t->started) {
        t->started = true;
        t->deadline = now + 30000;
    }
    if (now >= t->deadline) {
        will_wcp_selftest_fault(t, "deadline");
        return;
    }
    if (t->phase == WAIT_PEERS) {
        if (t->online != t->wanted)
            return;
        t->target = next_peer(t, 0);
        t->phase = PROBE;
        t->deadline = now + 90000;
        t->probe_at = now + 2u * t->config.heartbeat_ms;
        t->bulk_at = t->probe_at + t->config.local_id * 2500u;
    }
    if (t->phase == WAIT_RESULTS) {
        will_wcp_stats_t s;
        will_wcp_stats(wcp, &s);
        if (t->online != t->wanted || t->received != t->wanted ||
            t->dropped != t->wanted || !t->bulk_received || s.reassembly_used ||
            s.duplicates < t->config.peer_count ||
            s.retries < t->config.peer_count || !s.mac_ok)
            return;
        printf("selftest,result,%u,PASS,nodes=%zu,retries=%" PRIu64
               ",duplicates=%" PRIu64 ",mac_ok=%" PRIu64 "\n",
               t->config.local_id, t->config.peer_count + 1, s.retries,
               s.duplicates, s.mac_ok);
        t->passed = t->done = true;
        return;
    }
    if (!t->submitted) {
        if (now >= t->probe_at && (t->phase != BULK || now >= t->bulk_at))
            submit(t);
        return;
    }
    if (!t->confirmed || (t->phase != REJECT && !t->replied))
        return;
    t->confirmed = t->replied = t->submitted = false;
    if (t->phase == PROBE) {
        uint8_t next = next_peer(t, t->target);
        if (next)
            t->target = next;
        else {
            t->phase = REJECT;
            t->target = t->bulk_target;
        }
    } else if (t->phase == REJECT) {
        t->phase = BULK;
    } else {
        t->phase = WAIT_RESULTS;
    }
}
