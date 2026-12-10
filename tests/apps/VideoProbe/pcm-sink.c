/* Private native ISWA recorder. Only libc and the shared wire codec; no audio device. */
#define _GNU_SOURCE
#include "audio_bridge.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int reply(int peer, unsigned type, unsigned seq, unsigned char *msg, size_t len) {
    audio_wire_encode_hdr(msg, type, 0, seq, len);
    len += AUDIO_WIRE_HDR_SIZE;
    return send(peer, msg, len, MSG_NOSIGNAL) == (ssize_t)len;
}

static int record(int peer, unsigned session) {
    unsigned char msg[AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES + 1];
    unsigned char response[AUDIO_WIRE_HDR_SIZE + AUDIO_WIRE_READY_SIZE];
    unsigned char *body = msg + AUDIO_WIRE_HDR_SIZE, *result = response + AUDIO_WIRE_HDR_SIZE;
    audio_open_params_t open = {0};
    uint64_t frames = 0, limit = 0;
    unsigned stride = 0;
    FILE *raw = NULL;
    int ok = 0;
    for (;;) {
        ssize_t n = recv(peer, msg, sizeof(msg), 0);
        if (n == 0) { ok = 1; break; }
        if (n < 0 && errno == EINTR) continue;
        audio_wire_hdr_t hdr;
        if (n < AUDIO_WIRE_HDR_SIZE || audio_wire_decode_hdr(msg, n, &hdr) ||
                (size_t)n != AUDIO_WIRE_HDR_SIZE + hdr.payload_bytes) break;
        if (hdr.type == AUDIO_MSG_OPEN) {
            if (raw || audio_wire_decode_open(body, hdr.payload_bytes, &open)) break;
            stride = audio_bridge_frame_bytes(open.format, open.channels);
            limit = (uint64_t)12 * open.sample_rate;
            if (limit > 12u * 1024 * 1024 / stride) limit = 12u * 1024 * 1024 / stride;
            char name[32];
            snprintf(name, sizeof(name), "audio-%u.pcm", session);
            raw = fopen(name, "wbx");
            if (!raw) break;
            /* A retained prefix stays readable when the bounded session is stopped. */
            setvbuf(raw, NULL, _IONBF, 0);
            printf("open session=%u rate=%u channels=%u format=%u\n", session, open.sample_rate, open.channels, open.format);
            audio_ready_info_t ready = {.sample_rate=open.sample_rate, .channels=open.channels, .format=open.format,
                .frames_per_burst=512, .buffer_size_frames=2048, .buffer_capacity_frames=4096, .device_id=7,
                .perf_mode=AUDIO_PERF_LOW_LATENCY};
            if (!reply(peer, AUDIO_MSG_READY, hdr.seq, response, audio_wire_encode_ready(result, &ready))) break;
            continue;
        }
        if (!raw) break;
        if (hdr.type == AUDIO_MSG_PCM) {
            audio_pcm_hdr_t pcm;
            if (audio_wire_decode_pcm_hdr(body, hdr.payload_bytes, stride, &pcm)) break;
            uint64_t take = frames >= limit ? 0 : limit - frames;
            if (take > pcm.frames) take = pcm.frames;
            if (fwrite(body + AUDIO_WIRE_PCM_HDR_SIZE, stride, take, raw) != take) break;
            frames += pcm.frames;
            if (!(hdr.flags & AUDIO_FLAG_WANT_ACK)) continue;
        } else if (hdr.type < AUDIO_MSG_DRAIN || hdr.type > AUDIO_MSG_CLOSE || hdr.payload_bytes) break;
        audio_ack_info_t ack = {.stream_state=hdr.type == AUDIO_MSG_CLOSE ? AUDIO_STATE_CLOSED : AUDIO_STATE_STARTED,
                                .device_id=7, .frames_written=frames, .frames_read=frames};
        if (!reply(peer, AUDIO_MSG_ACK, hdr.seq, response, audio_wire_encode_ack(result, &ack))) break;
        if (hdr.type == AUDIO_MSG_CLOSE) { ok = 1; break; }
    }
    if (raw && fclose(raw)) ok = 0;
    if (ok && frames >= (uint64_t)8 * open.sample_rate && frames)
        printf("finished clip-length session=%u\n", session);
    return ok;
}

int main(int argc, char **argv) {
    struct sockaddr_un addr = {.sun_family=AF_UNIX};
    if (argc != 3 || strlen(argv[1]) >= sizeof(addr.sun_path)) return 2;
    char *end;
    long expected = strtol(argv[2], &end, 10);
    if (*end || expected <= 1 || expected > 0x7fffffff) return 2;
    alarm(145);
    umask(077);
    setvbuf(stdout, NULL, _IOLBF, 0);
    strcpy(addr.sun_path, argv[1]);
    int sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) || listen(sock, 4)) return 1;
    printf("listening %s\n", addr.sun_path);
    for (unsigned session = 1; session <= 4; session++) {
        int peer = accept(sock, NULL, NULL);
        struct ucred cred;
        socklen_t len = sizeof(cred);
        if (peer < 0 || getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &cred, &len) || len != sizeof(cred) ||
                cred.pid != expected || cred.uid != geteuid()) { puts("rejected peer"); return 1; }
        printf("peer session=%u pid=%d uid=%u\n", session, cred.pid, cred.uid);
        int ok = record(peer, session);
        close(peer);
        if (!ok) { puts("invalid ISWA session"); return 1; }
    }
    return 0;
}
