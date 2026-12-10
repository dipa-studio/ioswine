# Code Review: android/surface

Review of `android/surface/` for protocol correctness, SCM_RIGHTS handling, memfd size checks,
buffer index validation, integer overflow, socket error paths, and thread safety.

## Summary of Findings

| # | File:Line | Severity | Issue | Status |
|---|---|---|---|---|
| 1 | `src/server/server.c:388-422` | High | SCM_RIGHTS fd leak on header decode failure, length cap check, or mid-header recvmsg error/EOF | Fixed |
| 2 | `src/server/server.c:450-455` | High | SCM_RIGHTS fd on non-HELLO was ignored instead of treated as a protocol error per PROTOCOL.md | Fixed |
| 3 | `src/server/server.c:645-665, 480-495` | High | Connection race in `socket_thread`: `client_fd` not set until HELLO received, allowing multiple clients to run concurrently | Fixed |
| 4 | `src/server/server.c:287-343, 765-810` | High | Unsafe lock drop in `send_info_locked` inside `refresh_mapping_locked` breaking atomic state transitions | Fixed |
| 5 | `src/server/server.c:200-245` | High | Negative indexing and buffer overflow in `fill_bars` if offsets are negative or exceed stride | Fixed |
| 6 | `src/server/server.c:165-200` | Medium | Missing empty rectangle check in `blit_rect` causing potential underflow in coordinate clamping | Fixed |
| 7 | `src/server/server.c:265-275` | Medium | Missing null check on `wbuf.bits` and buffer dimensions after `ANativeWindow_lock` | Fixed |
| 8 | `src/server/server.c:470-485` | Medium | Incomplete stat check on memfd (`S_ISREG` missing, `need == 0` check missing) | Fixed |
| 9 | `src/server/server.c:455-460` | Medium | Duplicate HELLO on an active connection not rejected as protocol error | Fixed |
| 10 | `src/server/server.c:725-755` | Medium | Multi-touch `pointer_id` and `count` from Android event not clamped to protocol limits (`ISWS_MAX_POINTERS`) | Fixed |
| 11 | `src/server/server.c:815-825` | Low | FOCUS message sent before client handshake completes | Fixed |
| 12 | `src/common/protocol.c:122-125` | Medium | Potential `size_t` overflow in `isws_encode_present` before `m->damage_count` validation | Fixed |
| 13 | `src/common/protocol.c:140-145` | Medium | `isws_decode_present` did not validate `buffer_index < ISWS_NUM_BUFFERS` | Fixed |
| 14 | `src/common/protocol.c:205-215` | Low | `isws_decode_touch` did not reject `pointer_count == 0` | Fixed |
| 15 | `src/common/protocol.c:180-186` | Low | `isws_decode_frame_done` did not validate `status <= 1` | Fixed |
| 16 | `src/common/protocol.c:250-260` | Low | `isws_decode_info` did not validate non-zero dimensions for screen/client | Fixed |
| 17 | `src/client/ioswine-client.c:410-415` | Medium | SCM_RIGHTS fd leak on read error/EOF in loopback `fake_server_thread` | Fixed |
| 18 | `src/client/ioswine-client.c:363` | Low | Compiler warning: unused variable `frame` | Fixed |
| 19 | `src/server/server_egl.c:115-120` | Low | Shader leak in `isws_egl_init` if vertex shader succeeds but fragment shader fails | Fixed |

---

## Detailed Findings

### 1. SCM_RIGHTS file descriptor leak on error paths
- **File**: `android/surface/src/server/server.c:388-422`
- **Severity**: High
- **Description**: In `read_message()`, if ancillary data arrived in the first `recvmsg` chunk and subsequent recvmsg calls returned an error (or EOF), or if `isws_decode_header()` failed, or if `len > ISWS_MAX_PAYLOAD`, `passed_fd` was leaked. Furthermore, if a client sent multiple descriptors in one `SCM_RIGHTS` message, extra descriptors were leaked.
- **Fix**: Iterated through all descriptors in `CMSG_DATA` closing unexpected duplicates, and ensured `passed_fd` is closed before every error and EOF exit path in `read_message()`.

### 2. SCM_RIGHTS descriptor on non-HELLO messages ignored
- **File**: `android/surface/src/server/server.c:450-455`
- **Severity**: High
- **Description**: PROTOCOL.md specifies: "Any fd arriving on a non-HELLO message is closed and treated as a protocol error." The server closed the fd but continued processing messages, violating the protocol specification.
- **Fix**: Closed `passed_fd`, dispatched `send_error(fd, ISWS_ERR_BAD_MESSAGE, "unexpected fd on non-HELLO message")`, and broke out of the client loop to disconnect.

### 3. Connection race condition in `socket_thread`
- **File**: `android/surface/src/server/server.c:645-665, 480-495`
- **Severity**: High
- **Description**: `socket_thread` checked `bool busy = g_s.client_fd >= 0`. However, `client_thread` only set `g_s.client_fd = fd` after receiving and validating the HELLO message. If a second client connected before HELLO was validated (or if the first client stalled), `busy` evaluated to `false`. A second `client_thread` was launched and calling `reset_session_locked()` closed the first client's socket descriptor and clobbered global state.
- **Fix**: Set `g_s.client_fd = fd` atomically under `g_s.lock` immediately in `socket_thread` upon `accept()`. If `g_s.client_fd >= 0` already, returned `ISWS_ERR_INTERNAL` ("surface busy: another client connected") and closed the new connection immediately. Reverted `g_s.client_fd = -1` if `pthread_create` failed.

### 4. Unsafe lock dropping in `send_info_locked`
- **File**: `android/surface/src/server/server.c:287-343, 765-810`
- **Severity**: High
- **Description**: `send_info_locked()` dropped `g_s.lock` across `send_msg` and re-acquired it. Because it was called from `refresh_mapping_locked()`, which in turn was called by lifecycle handlers (`APP_CMD_INIT_WINDOW`, `APP_CMD_CONFIG_CHANGED`) and `client_thread`, dropping the lock mid-lifecycle exposed partial state and introduced thread races.
- **Fix**: Replaced with pure `refresh_mapping_locked(bool *send_info, isws_info_t *out_info)` which modifies state atomically under `g_s.lock` without dropping it, returning a snapshot. The caller invokes `send_info_unlocked()` after releasing `g_s.lock`.

### 5. Negative indexing and buffer overflow in `fill_bars`
- **File**: `android/surface/src/server/server.c:200-245`
- **Severity**: High
- **Description**: If `map->offset_x` or `map->offset_y` were slightly negative due to floating-point rounding (e.g. -0.0001f), `fx0` or `fy0` became negative. In `for (int32_t y = fy0; y < fy1; y++)`, `(size_t)y` wrapped to an enormous unsigned value, causing out-of-bounds memory writes into `dst`. In addition, lines were cleared with width `map->screen_w * 4` without clamping to `stride_px`.
- **Fix**: Clamped `fx0`, `fy0`, `fx1`, `fy1` within `[0, map->screen_w]` and `[0, map->screen_h]` and clamped row width against `stride_px`.

### 6. Missing empty rectangle checks in `blit_rect`
- **File**: `android/surface/src/server/server.c:165-200`
- **Severity**: Medium
- **Description**: If `blit_rect` was passed a rectangle with zero width or height, or if destination bounds collapsed (`dx1 <= dx0` or `dy1 <= dy0`), source coordinate clamping `sy = sr->y + sr->h - 1` could underflow to `sr->y - 1`.
- **Fix**: Added guard `if (dst_stride_px <= 0 || !dst || !src || sr->w == 0 || sr->h == 0) return;` and `if (dx1 <= dx0 || dy1 <= dy0) return;`, and clamped `sx` and `sy` to `[0, map->client_w - 1]` and `[0, map->client_h - 1]`.

### 7. Missing buffer validation on `ANativeWindow_lock`
- **File**: `android/surface/src/server/server.c:265-275`
- **Severity**: Medium
- **Description**: In some GPU failure modes or driver resets, `ANativeWindow_lock` can return 0 with `wbuf.bits == NULL` or non-positive dimensions.
- **Fix**: Added validation for `!wbuf.bits || wbuf.width <= 0 || wbuf.height <= 0 || wbuf.stride <= 0` prior to writing.

### 8. Memfd validation gaps
- **File**: `android/surface/src/server/server.c:470-485`
- **Severity**: Medium
- **Description**: If `isws_memfd_size` failed or returned 0, `st.st_size < need` was bypassed. Furthermore, the descriptor was not checked for `S_ISREG(st.st_mode)`, allowing non-regular descriptors.
- **Fix**: Explicitly verified `need > 0`, `fstat == 0`, `S_ISREG(st.st_mode)`, and `st.st_size >= (off_t)need`.

### 9. Unhandled duplicate HELLO messages
- **File**: `android/surface/src/server/server.c:455-460`
- **Severity**: Medium
- **Description**: A duplicate HELLO on an established connection was processed as a re-connection, calling `reset_session_locked()` on the active session.
- **Fix**: Added check `if (hello_done)` to reject duplicate HELLO messages with `ISWS_ERR_BAD_MESSAGE` and terminate the connection.

### 10. Multi-touch pointer ID and count sanitization
- **File**: `android/surface/src/server/server.c:725-755`
- **Severity**: Medium
- **Description**: Android motion events can deliver pointer IDs >= 10 and counts > 10. PROTOCOL.md specifies pointer IDs in 0..9 and count in 1..10. Unsanitized IDs caused client decode errors and disconnections.
- **Fix**: Clamped/modulo mapped `pid` to `< ISWS_MAX_POINTERS` and clamped `send_count` to `<= ISWS_MAX_POINTERS` and `>= 1`.

### 11. Early FOCUS message dispatch
- **File**: `android/surface/src/server/server.c:815-825`
- **Severity**: Low
- **Description**: `APP_CMD_GAINED_FOCUS` dispatched FOCUS messages whenever `client_fd >= 0`, which could occur before the HELLO/READY handshake completed.
- **Fix**: Added check for `g_s.have_hello` before sending FOCUS.

### 12. Protocol buffer and bounds validation in `protocol.c`
- **File**: `android/surface/src/common/protocol.c`
- **Severity**: Medium
- **Description**:
  - `isws_encode_present`: Computed `16u + 16u * m->damage_count` before validating `m->damage_count <= ISWS_MAX_DAMAGE`.
  - `isws_decode_present`: Did not validate `buffer_index < ISWS_NUM_BUFFERS`.
  - `isws_decode_touch`: Did not reject `pointer_count == 0`.
  - `isws_decode_frame_done`: Did not validate `status <= 1`.
  - `isws_decode_info`: Did not validate positive screen and client dimensions.
- **Fix**: Validated all fields strictly according to PROTOCOL.md specifications, and added unit tests in `tests/host/test_protocol.c`.

### 13. Resource cleanup in `ioswine-client.c` and `server_egl.c`
- **File**: `android/surface/src/client/ioswine-client.c`, `android/surface/src/server/server_egl.c`
- **Severity**: Low/Medium
- **Description**:
  - `ioswine-client.c`: `passed_fd` leaked if `recvmsg` failed midway through reading in loopback fake server thread.
  - `server_egl.c`: Vertex shader `vs` leaked if fragment shader compilation failed in `isws_egl_init`.
- **Fix**: Closed `passed_fd` on all error branches in `fake_server_thread`; added `glDeleteShader(vs)` on `fs` compile failure.
