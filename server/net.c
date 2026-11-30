#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <sodium.h>
#include "server.h"

void server_set_session_password(const char *password)
{
    crypto_session_set_password(password);
}

static int tcp_send_line_enc(bf_socket_t fd, CryptoSession *cs, const char *line,
                             int n)
{
    if (crypto_session_tcp_send(fd, cs, line, (size_t)n) != 0)
        return -1;
    return 0;
}

static void handle_line_in_lobby(int player_num, char *line);

static int lobby_line_cb(void *ctx, char *line)
{
    int i = *(int *)ctx;
    handle_line_in_lobby(i, line);
    return 0;
}

/* Append formatted text; returns 0, or -1 if the buffer would overflow. */
static int lobby_append(char *buf, size_t cap, int *len, const char *fmt, ...)
{
    if (*len < 0 || (size_t)*len >= cap)
        return -1;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *len, cap - (size_t)*len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - (size_t)*len)
        return -1;
    *len += n;
    return 0;
}

static void send_lobby_banner(int i)
{
    Player *player = &players[i];
    char message_buffer[256];
    int message_length = 0;

    if (lobby_append(message_buffer, sizeof message_buffer, &message_length,
                     "Y %d", i) != 0) {
        drop(i);
        return;
    }
    for (int character_index = 0; character_index < NCHARS; character_index++)
        if (lobby_append(message_buffer, sizeof message_buffer, &message_length,
                         " %s", chars[character_index].name) != 0) {
            drop(i);
            return;
        }
    if (lobby_append(message_buffer, sizeof message_buffer, &message_length,
                     "\n") != 0) {
        drop(i);
        return;
    }
    if (tcp_send_line_enc(player->fd, &player->crypto, message_buffer,
                          message_length) != 0) {
        drop(i);
        return;
    }

    message_length = 0;
    if (lobby_append(message_buffer, sizeof message_buffer, &message_length,
                     "A") != 0) {
        drop(i);
        return;
    }
    for (int ai_index = 0; ai_index < NAIS; ai_index++)
        if (lobby_append(message_buffer, sizeof message_buffer, &message_length,
                         " %s", ais[ai_index].name) != 0) {
            drop(i);
            return;
        }
    if (lobby_append(message_buffer, sizeof message_buffer, &message_length,
                     "\n") != 0) {
        drop(i);
        return;
    }
    if (tcp_send_line_enc(player->fd, &player->crypto, message_buffer,
                          message_length) != 0) {
        drop(i);
        return;
    }

    message_length =
        snprintf(message_buffer, sizeof message_buffer, "U %" PRIx64 "\n",
                 (uint64_t)player->token);
    if (message_length < 0 ||
        (size_t)message_length >= sizeof message_buffer) {
        drop(i);
        return;
    }
    if (tcp_send_line_enc(player->fd, &player->crypto, message_buffer,
                          message_length) != 0) {
        drop(i);
        return;
    }

    fprintf(stderr, "slot %d connected\n", i);
}

static void finish_client_crypto(int i, const char *k_line)
{
    Player *player = &players[i];
    if (crypto_session_finish_handshake(&player->crypto, k_line) != 0) {
        fprintf(stderr, "slot %d: rejected client K handshake line\n", i);
        drop(i);
        return;
    }
    player->crypto_ready = 1;
    player->awaiting_version = 1;
    player->len = 0;

    char message_buffer[64];
    int message_length =
        snprintf(message_buffer, sizeof message_buffer, "V %s\n", BF_VERSION);
    if (tcp_send_line_enc(player->fd, &player->crypto, message_buffer,
                          message_length) != 0) {
        drop(i);
        return;
    }
}

/* Select screen (TCP): "L {U slot char ready bot}..."   (bot = 0 for humans,
   else AI index + 1) Match (UDP): "S tick winner ack {P slot ch x y hp lives
   meter face state invis eat}... Q vx vy frame stun grace invis_ticks hit fuel
   {J owner x y}... {B owner x y}... {Z owner x vx}... {X x y t}..." state: >= 0
   attacking (move index), -1 idle, -2 hitstun, -3 blocking, -4 flying, -5
   crouching, -6 crouching and blocking, -7 knocked down, -8 getting up from a trip.
   eat: gulp victim slot while digesting, else -1. J = shot, B = bomb, Z = ship,
   X = explosion. Q (viewer's own extra state) lets the client resume simulation.
   Invisible opponents have x, y and state hidden. */

void send_state(int v) {
    char buf[UDP_PKT_MAX];
    int n;

    if (srv_phase == LOBBY) {
        n = snprintf(buf, sizeof buf, "L");
        for (int k = 0; k < MAX_PLAYERS; k++)
            if (player_is_person_or_bot(&players[k]) &&
                n < (int)sizeof buf - 48)
                n += snprintf(buf + n, sizeof buf - n, " U %d %d %d %d", k,
                              players[k].s_character, players[k].ready,
                              players[k].bot ? players[k].diff + 1 : 0);
    } else { // NOT IN LOBBY
        n = snprintf(buf, sizeof buf, "S %d %d %d", srv_tick, srv_winner,
                     players[v].num_ack_by_server);

        // share players
        for (int k = 0; k < MAX_PLAYERS; k++) {
            Player *p = &players[k];
            if (!p->in_match)
                continue;

            // hide invisible players to everyone but themself
            int hide = p->body.invis && k != v;

            /* Knockdown (-7) while down; get-up (-8); hurt (-2) for normal hitstun. */
            int st = (p->body.stun && p->body.crouch) ? -7
                   : (p->body.stun && p->body.down) ? -8
                   : p->body.stun ? -2
                   : (p->body.block && p->body.crouch) ? -6   /* crouching block */
                   : p->body.block ? -3
                   : p->body.move >= 0 ? p->body.move
                   : p->body.flying ? -4
                   : p->body.crouch ? -5
                   : -1;
            
            /* Who this fighter is gulping (-1 if none). Clients draw the victim in-mouth. */
            int eat = (p->carry_t > 0 && p->carry_move && p->carry_move->gulp)
                          ? p->carry_slot
                          : -1;

            n += snprintf(buf + n, sizeof buf - n,
                          " P %d %d %d %d %d %d %d %d %d %d %d", k, p->s_character,
                          hide ? -1 : p->body.x, hide ? -1 : p->body.y, p->hp,
                          p->lives, p->body.meter, p->body.face, hide ? -1 : st,
                          p->body.invis > 0, eat);
        }

        // show player their stats
        if (players[v].in_match) {
            Body *b = &players[v].body;
            n += snprintf(buf + n, sizeof buf - n, " Q %d %d %d %d %d %d %d %d",
                          b->vx, b->vy, b->frame, b->stun, b->grace, b->invis,
                          b->hit, b->fuel);
        }

        // show projectiles
        for (int k = 0; k < MAXPROJ; k++)
            if (projectiles[k].on && n < (int)sizeof buf - 48)
                n += snprintf(buf + n, sizeof buf - n, " %c %d %d %d",
                              projectiles[k].bomb ? 'B' : 'J',
                              projectiles[k].owner, projectiles[k].x,
                              projectiles[k].y);

        // show ships
        for (int k = 0; k < MAX_PLAYERS; k++)
            if (ships[k].on && n < (int)sizeof buf - 48)
                n += snprintf(buf + n, sizeof buf - n, " Z %d %d %d %d", k,
                              ships[k].x, ships[k].y, ships[k].vx);

        // show explosions (kind + owner drive gib debris on the client)
        for (int k = 0; k < MAXBOOM; k++)
            if (explosions[k].on && n < (int)sizeof buf - 64)
                n +=
                    snprintf(buf + n, sizeof buf - n, " X %d %d %d %d %d",
                             explosions[k].x, explosions[k].y, explosions[k].t,
                             explosions[k].kind, explosions[k].owner);

        /* Bee swarm: W owner ticks_left — client draws bees around victims. */
        if (swarm.on && n < (int)sizeof buf - 32)
            n += snprintf(buf + n, sizeof buf - n, " W %d %d", swarm.owner, swarm.t);
    }

    if (n > (int)sizeof buf - 2)
        n = (int)sizeof buf - 2; /* snprintf reports the untruncated length */
    buf[n++] = '\n';

    if (srv_phase == LOBBY) { /* reliable: TCP */
        if (!players[v].crypto_ready || players[v].awaiting_version)
            return; /* wait for V match before L (keeps banner order V then Y/A/U) */
        if (tcp_send_line_enc(players[v].fd, &players[v].crypto, buf, n) != 0)
            drop(v);
    } else if (players[v].udp_ok) { /* lossy is fine: UDP */
        unsigned char wire[UDP_PKT_MAX + 64];
        size_t wire_len;
        if (crypto_session_udp_seal(&players[v].crypto, wire, sizeof wire, buf,
                                    (size_t)n, &wire_len) != 0)
            return;
        sendto(udp_fd, (const char *)wire, (int)wire_len, 0,
               (struct sockaddr *)&players[v].udp_addr,
               sizeof players[v].udp_addr);
    }
}

static void push_input(Player *player, int mask) {
    if (player->q_num == INPUT_QMAX) { /* full: drop the oldest */
        player->q_head = (player->q_head + 1) % INPUT_QMAX;
        player->q_num--;
        player->num_ack_by_server++;
    }
    player->q[(player->q_head + player->q_num++) % INPUT_QMAX] = mask;
}

/* Inputs arrive as seq, seq+1, ... and may be duplicated, late or missing. Skip
   ones already seen; for a gap, repeat the last input so the numbering (and the
   ack) stays aligned. */
static void apply_udp_inputs(Player *player, uint32_t seq, const int *inputs,
                             int count) {
    for (int j = 0; j < count; j++) {

        uint32_t s = (uint32_t)seq + j;
        int32_t d = (int32_t)(s - player->next_seq); /* signed distance */
        if (d < 0)
            continue; /* duplicate */
        int gap = d;
        if (gap > MAX_UDP_GAP)
            continue; /* or drop the player */

        int fill = gap < INPUT_QMAX ? gap : INPUT_QMAX;
        for (int g = 0; g < fill; g++)
            push_input(player, player->last_in);

        player->num_ack_by_server +=
            gap - fill; /* a huge jump: count skipped inputs as consumed */
        push_input(player, inputs[j]);
        player->last_in = inputs[j];
        player->next_seq = s + 1;
    }
}

static void handle_line_in_lobby(int player_num, char *line) {
    Player *player = &players[player_num];
    int character, ai;

    if (player->awaiting_version) {
        const char *ver = NULL;
        if (line[0] == 'V' && line[1] == ' ')
            ver = line + 2;
        else if (line[0] == 'V' && line[1] == '\0')
            ver = "";
        if (!ver || strcmp(ver, BF_VERSION) != 0) {
            fprintf(stderr,
                    "slot %d: version mismatch (client '%s' server '%s')\n",
                    player_num, ver ? ver : "(missing)", BF_VERSION);
            drop(player_num);
            return;
        }
        player->awaiting_version = 0;
        send_lobby_banner(player_num);
        return;
    }

    if (srv_phase == LOBBY && !player->in_match &&
        sscanf(line, "B %d %d", &character, &ai) == 2)
        add_bot(character, ai); /* B <char> <diff>: 0 Easy, 1 Normal, 2 Hard */
    else if (srv_phase == LOBBY && !player->in_match &&
             sscanf(line, "X %d", &character) == 1)
        del_bot(character); /* X <slot> removes a bot */
    else if (sscanf(line, "J %d", &character) == 1 && !player->in_match &&
             !player->ready) {
        /* J <char>: hover/pick; CHAR_RANDOM locks in Random until match start.
           Locked-in fighters can't change. Out-of-range falls back to 0. */
        if (character == CHAR_RANDOM) {
            player->s_character = CHAR_RANDOM;
            player->pick_random = 1;
        } else if (character >= 0 && character < NCHARS) {
            player->s_character = character;
            player->pick_random = 0;
        } else {
            player->s_character = 0;
            player->pick_random = 0;
        }
    } else if (line[0] == 'R' && srv_phase == LOBBY && !player->in_match)
        player->ready ^= 1;
}

void read_client_in_lobby(int i) {
    Player *player = &players[i];
    unsigned char chunk[CRYPTO_SESSION_TCP_IO_MAX];
    bf_ssize_t n = recv(player->fd, (char *)chunk, (int)sizeof chunk, 0);

    if (n == 0 || (n < 0 && !bf_wouldblock())) {
        drop(i);
        return;
    }

    if (n < 0)
        return;

    if (!player->crypto_ready) {
        if (player->len + n >= (int)sizeof player->buf) {
            drop(i);
            return;
        }
        memcpy(player->buf + player->len, chunk, (size_t)n);
        player->len += (int)n;
        char *newline = memchr(player->buf, '\n', (size_t)player->len);
        if (!newline)
            return;
        *newline = 0;
        int total = player->len;
        int k_line_len = (int)(newline - player->buf) + 1;
        finish_client_crypto(i, player->buf);
        if (player->fd == BF_INVALID_SOCKET)
            return;
        if (k_line_len < total) {
            int tail = total - k_line_len;
            if (crypto_session_tcp_feed(&player->crypto, player->buf + k_line_len,
                                        (size_t)tail, lobby_line_cb, &i) != 0)
                drop(i);
        }
        player->len = 0;
        return;
    }

    if (crypto_session_tcp_feed(&player->crypto, chunk, (size_t)n,
                                lobby_line_cb, &i) != 0) {
        drop(i);
        return;
    }
    if (player->crypto.plain_len >= 63 &&
        !memchr((char *)player->crypto.plain_accum, '\n',
                (size_t)player->crypto.plain_len))
        drop(i);
}

/*
 * Drain the UDP socket. Every packet must name a connected player slot and
 * carry that player's token.
 *
 * Packet format:
 *   <type> <slot> <token-hex> [sequence input0 input1 ...]
 *
 * Gameplay input packets use type 'I'.
 */

void read_udp(void) {
    /* Cap orphan full-slot decrypt scans so a UDP flood cannot burn CPU. */
    int orphan_scans = 0;
    const int max_orphan_scans = 32;

    for (int packets_processed = 0;
         packets_processed < MAX_UDP_PACKETS_PER_CALL; packets_processed++) {

        /* Recv only as much ciphertext as can decrypt into packet[]. */
        char packet[UDP_PKT_MAX + 1];
        unsigned char wire[UDP_PKT_MAX + 1 + crypto_secretbox_NONCEBYTES +
                           crypto_secretbox_MACBYTES];
        struct sockaddr_in sender_addr;
        bf_socklen_t sender_addr_len = sizeof sender_addr;

        bf_ssize_t bytes_received =
            recvfrom(udp_fd, (char *)wire, (int)sizeof wire, 0,
                     (struct sockaddr *)&sender_addr, &sender_addr_len);

        /* Stop when no packet is available (normally EAGAIN: drained). */
        if (bytes_received < 0)
            return;

        int player_slot = -1;
        size_t plain_len = 0;
        Player *player = NULL;

        /* Prefer the player already bound to this source (one decrypt). */
        for (int try = 0; try < MAX_PLAYERS; try++) {
            Player *cand = &players[try];
            if (cand->fd == BF_INVALID_SOCKET || !cand->crypto_ready || !cand->udp_ok)
                continue;
            if (cand->udp_addr.sin_addr.s_addr != sender_addr.sin_addr.s_addr ||
                cand->udp_addr.sin_port != sender_addr.sin_port)
                continue;
            if (crypto_session_udp_open(&cand->crypto, wire, (size_t)bytes_received,
                                        packet, sizeof packet, &plain_len) != 0)
                continue;
            player = cand;
            break;
        }

        /* First bind / hello from a new address: try remaining sessions. */
        if (!player) {
            if (++orphan_scans > max_orphan_scans)
                continue; /* drop under flood; keep serving known peers */
            for (int try = 0; try < MAX_PLAYERS; try++) {
                Player *cand = &players[try];
                if (cand->fd == BF_INVALID_SOCKET || !cand->crypto_ready)
                    continue;
                if (cand->udp_ok &&
                    cand->udp_addr.sin_addr.s_addr == sender_addr.sin_addr.s_addr &&
                    cand->udp_addr.sin_port == sender_addr.sin_port)
                    continue; /* already failed in the prefer pass */
                if (crypto_session_udp_open(&cand->crypto, wire,
                                            (size_t)bytes_received, packet,
                                            sizeof packet, &plain_len) != 0)
                    continue;
                player = cand;
                break;
            }
        }
        if (!player)
            continue;

        packet[plain_len] = '\0';

        /* Parse the header: type, player slot, and hexadecimal token. */
        char packet_type;
        uint64_t packet_token;
        int header_length = 0;

        if (sscanf(packet, "%c %d %" SCNx64 " %n", &packet_type, &player_slot,
                   &packet_token, &header_length) != 3)
            continue; /* malformed header */

        /* Reject slot numbers outside the player array. */
        if (player_slot < 0 || player_slot >= MAX_PLAYERS)
            continue;

        if (player != &players[player_slot] || player->token == 0 ||
            packet_token != (uint64_t)player->token)
            continue; /* unknown or forged */

        /* Bind / rebind only on first packet or explicit H (NAT hello).
           Input packets from a new IP cannot steal the return path. */
        int same_addr =
            player->udp_ok &&
            player->udp_addr.sin_addr.s_addr == sender_addr.sin_addr.s_addr &&
            player->udp_addr.sin_port == sender_addr.sin_port;
        if (!player->udp_ok || packet_type == 'H') {
            player->udp_addr = sender_addr;
            player->udp_ok = 1;
        } else if (!same_addr) {
            continue;
        }
        player->last_udp_ms = now_ms();

        /* Only input packets during active play, from players in the match,
         * carry data that needs to be parsed. */
        if (packet_type != 'I' || srv_phase != PLAY || !player->in_match ||
            header_length == 0)
            continue;

        /* Start parsing just after the header. */
        char *parse_cursor = packet + header_length;
        char *parse_end;

        /* Skip whitespace before the sequence number. */
        while (*parse_cursor == ' ' || *parse_cursor == '\t')
            parse_cursor++;

        /* strtoull() accepts a leading '-', so reject it explicitly. */
        if (*parse_cursor == '-')
            continue;

        /* Parse the sequence number of the first input in this packet. */
        errno = 0;
        unsigned long long parsed_sequence =
            strtoull(parse_cursor, &parse_end, 10);

        /* Reject missing digits, overflow, or values too large for 32 bits. */
        if (parse_end == parse_cursor || errno == ERANGE ||
            parsed_sequence > UINT32_MAX)
            continue;

        uint32_t first_sequence = (uint32_t)parsed_sequence;

        /* Parse the input values that follow the sequence number. */
        int input_masks[UDP_MAX_INPUTS];
        int input_count = 0;

        parse_cursor = parse_end;
        while (input_count < UDP_MAX_INPUTS) {
            long parsed_input = strtol(parse_cursor, &parse_end, 10);

            /* Stop at the end of the packet or at non-numeric text. */
            if (parse_end == parse_cursor)
                break;

            input_masks[input_count++] = (int)parsed_input;
            parse_cursor = parse_end;
        }

        /* Queue the inputs, handling duplicates, gaps, and acknowledgements. */
        apply_udp_inputs(player, first_sequence, input_masks, input_count);
    }
}

/* In a match a human must keep talking over UDP, or they are dropped. */
void check_udp_timeouts(void) {
    long long now = now_ms();
    for (int i = 0; i < MAX_PLAYERS; i++)
        if (players[i].fd != BF_INVALID_SOCKET && players[i].in_match &&
            now - players[i].last_udp_ms > UDP_TIMEOUT_MS) {
            fprintf(stderr, "slot %d: no UDP for %d ms\n", i, UDP_TIMEOUT_MS);
            drop(i);
        }
}

void accept_client_to_lobby(bf_socket_t listen_fd) {
    bf_socket_t fd = accept(listen_fd, NULL, NULL);
    int one = 1, slot = -1;

    if (fd == BF_INVALID_SOCKET)
        return;

    for (int i = 0; i < MAX_PLAYERS; i++)
        if (!player_is_person_or_bot(&players[i])) {
            slot = i;
            break;
        }

    /* Check if server is full */
    if (slot < 0) {
        bf_close(fd);
        return;
    }

    /* Setup player struct */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    memset(&players[slot], 0, sizeof players[slot]);
    players[slot].fd = fd;
    players[slot].body.move = -1;
    players[slot].token = make_token();
    players[slot].crypto_ready = 0;
    crypto_session_begin(&players[slot].crypto);

    char message_buffer[128];
    int message_length =
        crypto_session_format_k_line(message_buffer, sizeof message_buffer,
                                   &players[slot].crypto);
    if (message_length < 0) {
        drop(slot);
        return;
    }
    bf_set_nonblock(fd, 0);
    bf_ssize_t sent = send(fd, message_buffer, message_length, 0);
    bf_set_nonblock(fd, 1);
    if (sent != message_length) {
        drop(slot);
        return;
    }
}
