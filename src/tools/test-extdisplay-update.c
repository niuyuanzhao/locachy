/* Drive the production update state/command code and broker policy. No host jobs
 * or power requests are made: only the temporary peer records are mutable. */
#include "../progs/extdisplay-update.c"
#define main broker_program_main
#include "../progs/extdisplay-broker.c"
#undef main

static int failures;

static void check(int ok, const char *what)
{
    printf("%s: update: %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}

static int is_field(struct json_object *obj, const char *name, const char *text)
{
    const char *got = jobj_str_strict(obj, name);
    return got && !strcmp(got, text);
}

static void wire_state(void)
{
    struct update_session *s = calloc(1, sizeof *s);
    if (!s) { check(0, "allocate update state"); return; }
    static const char fingerprint[] = "0011223344556677889900112233445566778899";
    s->jobs_ok = 1;
    s->locked = 1;
    s->pending = 3;
    strcpy(s->host.blockers, "program:term");
    strcpy(s->last.state, "keys");
    check(aur_key_feed(&s->keys, &s->nkeys, &s->key_cap, "Source key to trust: example "
                       "0011223344556677889900112233445566778899") == 1, "read full source key fingerprint");
    struct json_object *o = state_json(s), *key = json_object_array_get_idx(jobj_arr(o, "trustKeys"), 0);
    check(is_field(o, "type", "state") && is_field(o, "phase", "trust_needed") &&
          is_field(o, "trustCommand", "sudo /usr/local/bin/locachy-build --trust-key 0011223344556677889900112233445566778899") &&
          is_field(key, "fingerprint", fingerprint) && is_field(key, "package", "example") &&
          is_field(o, "blockers", s->host.blockers) &&
          json_object_is_type(jobj_get(o, "locked"), json_type_boolean) && json_object_get_boolean(jobj_get(o, "locked")) &&
          json_object_is_type(jobj_get(o, "canReload"), json_type_boolean) && json_object_get_boolean(jobj_get(o, "canReload")) &&
          jobj_int_range(o, "pendingCount", 3, 3, NULL) == 0, "trust state preserves exact wire types and the local command");
    json_object_put(o);

    strcpy(s->last.state, "choices");
    aur_prov_feed(&s->choices, "AUR provider to choose: capability capability>=2");
    aur_prov_feed(&s->choices, "AUR provider option: capability\texample\t2\t0\t0\tExample");
    o = state_json(s);
    struct json_object *choice = json_object_array_get_idx(jobj_arr(o, "choices"), 0);
    check(is_field(o, "phase", "choices_needed") && is_field(choice, "spec", "capability>=2") &&
          is_field(choice, "command", "sudo /usr/local/bin/locachy-build --set-provider capability PACKAGE") &&
          !strcmp(jobj_arr_str(jobj_arr(choice, "options"), 0), "example"), "provider choices and options have the required shape");
    json_object_put(o);

    s->last.state[0] = '\0';
    s->host.step = UPDATE_WAITING_RESTART;
    strcpy(s->host.restart_why, "kernel");
    strcpy(s->host.method, "kexec");
    strcpy(s->host.blockers, "compute:env-dev (1 SSH; GPU active)");
    o = state_json(s);
    check(is_field(o, "phase", "restart_needed") && is_field(o, "restartWhy", "kernel") &&
          is_field(o, "method", "kexec") && is_field(o, "detail", "") &&
          is_field(o, "blockers", "compute:env-dev (1 SSH; GPU active)") && !jobj_get(o, "canRestart"),
          "restart state sends structured blockers cleanly without duplicating them in detail or offering remote reboot");
    json_object_put(o);

    static const char ping[] = "{\"type\":\"ping\",\"t\":1700}", pong[] = "{\"type\":\"pong\",\"t\":1700}";
    static const char bad[] = "{\"type\":\"trust-key\"}", bad_restart[] = "{\"type\":\"restart\"}", bad_ping[] = "{\"type\":\"ping\",\"t\":1.5}";
    int ping_ok = command(s, ping, sizeof ping - 1) == 0 && s->tx.head &&
        s->tx.head->len == sizeof(uint32_t) + sizeof pong - 1 && !memcmp(s->tx.head->data + sizeof(uint32_t), pong, sizeof pong - 1);
    check(ping_ok && command(s, bad, sizeof bad - 1) < 0 && command(s, bad_restart, sizeof bad_restart - 1) < 0 &&
          command(s, bad_ping, sizeof bad_ping - 1) < 0,
          "ping retains the integer; trust, host-restart and invalid ping verbs are rejected");
    base_tx_clear(&s->tx);
    static const char reload[] = EXTDISPLAY_RELOADING_JSON;
    int notify[2], stream[2];
    int reload_ok = socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, notify) == 0 &&
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, stream) == 0;
    if (reload_ok) {
        char got[sizeof reload + sizeof(uint32_t)], verb[16];
        struct base_tls_io io = { .fd = stream[0] };
        s->notify = notify[0];
        reload_ok = reload_request(s) == 0 && base_tx_drain(&s->tx, &io, tx_sent, s) == BASE_IO_OK &&
            recv(stream[1], got, sizeof got, MSG_DONTWAIT) == (ssize_t)sizeof got - 1 &&
            !memcmp(got + sizeof(uint32_t), reload, sizeof reload - 1) &&
            recv(notify[1], verb, sizeof verb, MSG_DONTWAIT) == (ssize_t)sizeof EXTDISPLAY_UPDATE_RELOAD - 1 &&
            !memcmp(verb, EXTDISPLAY_UPDATE_RELOAD, sizeof EXTDISPLAY_UPDATE_RELOAD - 1);
        close(notify[0]); close(notify[1]); close(stream[0]); close(stream[1]);
    }
    check(reload_ok, "reloading is framed before the exact local reload verb");
    base_tx_clear(&s->tx);
    char plan[] = "checked\t2027-01-01\nhost\tnote\tinfo\t\t\nhost\trepo\tfixture\t1\t2";
    check(plan_count(plan, 1) == 1, "cached TSV counts work rather than notes");
    free(s->keys);
    free(s);
}

static int peer_file(const char *id, unsigned char key)
{
    char path[sizeof BROKER_PEERS_DIR + BASE_PEER_ID_SIZE + 16], text[640], hex[2 * BASE_PEER_PSK_SIZE + 1];
    uint8_t psk[BASE_PEER_PSK_SIZE] = { key };
    base_hex_encode(psk, sizeof psk, hex);
    snprintf(path, sizeof path, "%s/peers/%s.json", BROKER_PEERS_DIR, id);
    int n = snprintf(text, sizeof text, "{\"version\":1,\"peer_id\":\"%s\",\"name\":\"Fixture\","
                     "\"extdisplay_identity\":\"locachy-peer-%s\",\"extdisplay_psk_hex\":\"%s\","
                     "\"scopes\":[\"extdisplay\"]}", id, id, hex);
    return n > 0 && (size_t)n < sizeof text && conf_write_atomic(path, text, (size_t)n, 0600) == 0;
}

static int packet_is(int fd, const char *expected, int rights)
{
    char text[EXTDISPLAY_BROKER_LINE_MAX];
    int passed = -1;
    size_t nfd = 0;
    ssize_t n = base_packet_recv(fd, text, sizeof text, &passed, 1, &nfd, MSG_DONTWAIT);
    base_close(passed);
    return n == (ssize_t)strlen(expected) && nfd == (size_t)rights && !memcmp(text, expected, (size_t)n);
}

static int pump_reports(const char *text)
{
    char buf[EXTDISPLAY_BROKER_LINE_MAX];
    base_copy_z(buf, sizeof buf, text);
    return pump_reply(buf) == 0;
}

static void broker_policy(void)
{
    static const char *const ids[] = { "0011223344556677", "1122334455667788" };
    int pump[2], front[2];
    int ok = peer_file(ids[0], 1) && peer_file(ids[1], 2) &&
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pump) == 0 &&
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, front) == 0;
    check(ok, "real peer records and broker channels are available");
    if (!ok) return;
    P.status = pump[0];
    control = front[0];
    L.state = READY;
    L.code_accepted = 1;
    P.acked = 1;
    load_peers();
    int peer = P.peers.peer_count == 2 && strcmp(ids[0], P.hosts[0].id) ? 1 : 0;
    check(P.peers.peer_count == 2, "load both paired PSKs");
    if (P.peers.peer_count != 2) return;
    char reply[64], rm_path[sizeof BROKER_PEERS_DIR + BASE_PEER_ID_SIZE + 16];
    snprintf(reply, sizeof reply, "update 10 %d 0", peer);
    check(pump_reports(reply) && packet_is(pump[1], "drop 10 refused off", 0) && !*offer_does(), "disabled policy refuses update slot 10 and hides TXT u");
    remote_update_enabled = 1;
    check(pump_reports("update 11 -2 0") && packet_is(pump[1], "drop 11 refused scope", 0), "a cable session credential cannot request update");
    snprintf(reply, sizeof reply, "update 12 %d 0", peer);
    check(pump_reports(reply) && packet_is(pump[1], "activate 12", 1) && !strcmp(offer_does(), "du"),
          "any paired peer activates and display-only mode exposes TXT du (keeping d)");
    sending = SEND_ON;
    check(!strcmp(offer_does(), "dsu"), "send-on mode exposes TXT dsu");
    sending = SEND_NOW;
    check(!strcmp(offer_does(), "snu"), "send-now mode exposes TXT snu");
    sending = SEND_OFF;
    snprintf(reply, sizeof reply, "updater 12 cable %s Fixture", ids[0]);
    check(pump_reports("active 12") && packet_is(front[1], reply, 1), "updating acknowledgement passes exactly one stream to the frontend");
    check(pump_reports("reloading 12") && packet_is(front[1], "updater-flushed 12", 0), "TLS flush forwards the reload acknowledgement");
    snprintf(reply, sizeof reply, "update 13 %d 0", !peer);
    check(pump_reports(reply) && packet_is(pump[1], "drop 13 refused busy", 0), "a different paired host is refused busy");
    snprintf(reply, sizeof reply, "update 14 %d 0", peer);
    check(pump_reports(reply) && packet_is(pump[1], "drop 12 closing", 0) &&
          packet_is(front[1], "updater-ended 12 replaced", 0) && packet_is(pump[1], "activate 14", 1),
          "a newer link from the same peer replaces only its update stream");
    snprintf(rm_path, sizeof rm_path, "%s/peers/%s.json", BROKER_PEERS_DIR, ids[0]);
    check(unlink(rm_path) == 0 && !still_paired(peer), "live peer revocation is read from the authoritative records");
    snprintf(reply, sizeof reply, "update 15 %d 0", peer);
    check(pump_reports(reply) && packet_is(pump[1], "drop 15 refused scope", 0), "a live-revoked paired identity is refused");
    pump_stop();
    close(pump[1]); close(front[0]); close(front[1]);
    base_close(peers_watch); base_close(peer_records);
}

int main(void)
{
    struct extdisplay_discovery_offer offer = { .does = "dsnu" };
    const char *arg = NULL;
    check(extdisplay_discovery_does_valid(&offer) && lobby_id("15 reason", &arg) == 15 && !strcmp(arg, "reason") &&
          lobby_id("16", &arg) < 0, "TXT supports all four letters and the slot parser reaches 15");
    strcpy(offer.does, "uu");
    int duplicate = extdisplay_discovery_does_valid(&offer);
    strcpy(offer.does, "ux");
    check(!duplicate && !extdisplay_discovery_does_valid(&offer), "TXT rejects duplicates and unassigned letters");
    wire_state();
    broker_policy();
    return failures != 0;
}
