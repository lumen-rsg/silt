#include "fd_internal.h"

#include <poll.h>

int silt_descriptor_poll_ready(int descriptor, short events,
                               short* revents_out, int* waitable_out) {
    if (!revents_out || !waitable_out) return -1;
    *revents_out = 0;
    *waitable_out = 0;
    silt_fd_initialize();
    if (descriptor < 0 || descriptor >= SILT_DESCRIPTOR_MAX
        || g_silt_descriptors[descriptor].description == 0) {
        *revents_out = POLLNVAL;
        return 0;
    }
    SiltOpenDescription* desc = &g_silt_descriptions[g_silt_descriptors[descriptor].description - 1U];
    short rev = 0;
    switch (desc->kind) {
    case SILT_DESCRIPTION_NULL:
    case SILT_DESCRIPTION_ZERO:
    case SILT_DESCRIPTION_URANDOM:
    case SILT_DESCRIPTION_FILE:
    case SILT_DESCRIPTION_DIRECTORY:
    case SILT_DESCRIPTION_SHM:
        rev = (short)(events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM));
        *revents_out = rev;
        return 0;
    case SILT_DESCRIPTION_UNIX_UNBOUND:
        *revents_out = POLLHUP;
        return 0;
    case SILT_DESCRIPTION_UNIX_LISTEN: {
        int64_t r = (int64_t)sys_rpc(desc->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
        if (r < 0) { *revents_out = POLLERR; return 0; }
        if (r & NEVA_BYTE_STREAM_READABLE) rev |= (short)(events & (POLLIN | POLLRDNORM));
        if (r & NEVA_BYTE_STREAM_PEER_CLOSED) rev |= POLLHUP;
        *revents_out = rev;
        *waitable_out = (rev == 0) ? 1 : 0;
        return 0;
    }
    case SILT_DESCRIPTION_EVENTFD:
        return silt_eventfd_poll_ready(desc, events, revents_out, waitable_out);
    case SILT_DESCRIPTION_TIMERFD:
        return silt_timerfd_poll_ready(desc, events, revents_out, waitable_out);
    case SILT_DESCRIPTION_PIPE_READ: {
        int64_t r = (int64_t)sys_rpc(desc->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
        if (r < 0) {
            *revents_out = POLLERR;
            return 0;
        }
        if (r & NEVA_BYTE_STREAM_READABLE) rev |= (short)(events & (POLLIN | POLLRDNORM));
        if (r & NEVA_BYTE_STREAM_PEER_CLOSED) rev |= POLLHUP;
        *revents_out = rev;
        *waitable_out = (rev == 0) ? 1 : 0;
        return 0;
    }
    case SILT_DESCRIPTION_PIPE_WRITE: {
        int64_t r = (int64_t)sys_rpc(desc->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
        if (r < 0) {
            *revents_out = POLLERR;
            return 0;
        }
        if (r & NEVA_BYTE_STREAM_PEER_CLOSED) rev |= POLLERR;
        else if (r & NEVA_BYTE_STREAM_WRITABLE) rev |= (short)(events & (POLLOUT | POLLWRNORM));
        *revents_out = rev;
        *waitable_out = (rev == 0) ? 1 : 0;
        return 0;
    }
    case SILT_DESCRIPTION_TTY:
    case SILT_DESCRIPTION_PTY_SLAVE: {
        NevaServiceResult res = sys_service_call(
            desc->handle, PTY_SLAVE_RPC_QUERY, NEVA_TTY_QUERY_READINESS,
            0, 0, 0, NEVA_DEADLINE_INFINITE);
        if ((int64_t)res.value < 0) {
            *revents_out = POLLERR;
            return 0;
        }
        if (res.value & NEVA_TTY_READY_READABLE) rev |= (short)(events & (POLLIN | POLLRDNORM));
        if (res.value & NEVA_TTY_READY_WRITABLE) rev |= (short)(events & (POLLOUT | POLLWRNORM));
        if (res.value & NEVA_TTY_READY_HUNG_UP) rev |= POLLHUP;
        *revents_out = rev;
        *waitable_out = (rev == 0) ? 1 : 0;
        return 0;
    }
    case SILT_DESCRIPTION_PTY_MASTER: {
        NevaServiceResult res = sys_service_call(
            desc->handle, PTY_MASTER_RPC_QUERY, NEVA_TTY_QUERY_READINESS,
            0, 0, 0, NEVA_DEADLINE_INFINITE);
        if ((int64_t)res.value < 0) {
            *revents_out = POLLERR;
            return 0;
        }
        if (res.value & NEVA_TTY_READY_READABLE) rev |= (short)(events & (POLLIN | POLLRDNORM));
        if (res.value & NEVA_TTY_READY_WRITABLE) rev |= (short)(events & (POLLOUT | POLLWRNORM));
        if (res.value & NEVA_TTY_READY_HUNG_UP) rev |= POLLHUP;
        *revents_out = rev;
        *waitable_out = (rev == 0) ? 1 : 0;
        return 0;
    }
    case SILT_DESCRIPTION_SOCKET:
        return silt_socket_poll_ready(
            (int)(desc->handle - 1U), events, revents_out, waitable_out);
    case SILT_DESCRIPTION_SOCKETPAIR: {
        short pair_rev = 0;
        if (!desc->handle) {
            if (events & (POLLIN | POLLRDNORM)) pair_rev |= (short)(events & (POLLIN | POLLRDNORM));
            pair_rev |= POLLHUP;
        } else {
            int64_t r = (int64_t)sys_rpc(desc->handle, BYTE_STREAM_RPC_QUERY, 0, 0);
            if (r < 0) pair_rev |= POLLERR;
            else {
                if (r & NEVA_BYTE_STREAM_READABLE) pair_rev |= (short)(events & (POLLIN | POLLRDNORM));
                if (r & NEVA_BYTE_STREAM_PEER_CLOSED) pair_rev |= POLLHUP;
            }
        }
        if (!desc->aux_handle) {
            pair_rev |= POLLHUP;
            if (events & (POLLOUT | POLLWRNORM)) pair_rev |= POLLERR;
        } else if (events & (POLLOUT | POLLWRNORM)) {
            int64_t w = (int64_t)sys_rpc(desc->aux_handle, BYTE_STREAM_RPC_QUERY, 0, 0);
            if (w < 0) pair_rev |= POLLERR;
            else if (w & NEVA_BYTE_STREAM_PEER_CLOSED) pair_rev |= POLLERR;
            else if (w & NEVA_BYTE_STREAM_WRITABLE) pair_rev |= (short)(events & (POLLOUT | POLLWRNORM));
        }
        *revents_out = pair_rev;
        *waitable_out = (pair_rev == 0) ? 1 : 0;
        return 0;
    }
    default:
        *revents_out = POLLNVAL;
        return 0;
    }
}

uint32_t silt_descriptor_dup_wait_event(int descriptor, short events) {
    silt_fd_initialize();
    if (descriptor < 0 || descriptor >= SILT_DESCRIPTOR_MAX
        || g_silt_descriptors[descriptor].description == 0) {
        return 0;
    }
    SiltOpenDescription* desc = &g_silt_descriptions[g_silt_descriptors[descriptor].description - 1U];
    if (desc->kind == SILT_DESCRIPTION_PIPE_READ
        || desc->kind == SILT_DESCRIPTION_PIPE_WRITE
        || desc->kind == SILT_DESCRIPTION_UNIX_LISTEN
        || desc->kind == SILT_DESCRIPTION_EVENTFD) {
        int64_t ev = (int64_t)sys_rpc(
            desc->handle, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
        return (ev > 0 && ev <= UINT32_MAX) ? (uint32_t)ev : 0;
    }
    if (desc->kind == SILT_DESCRIPTION_SOCKETPAIR) {
        uint32_t target = ((events & (POLLIN | POLLRDNORM)) && desc->handle)
            ? desc->handle
            : (((events & (POLLOUT | POLLWRNORM)) && desc->aux_handle)
                ? desc->aux_handle
                : desc->handle);
        if (!target) return 0;
        int64_t ev = (int64_t)sys_rpc(
            target, BYTE_STREAM_RPC_DUP_CHANGE_EVENT, 0, 0);
        return (ev > 0 && ev <= UINT32_MAX) ? (uint32_t)ev : 0;
    }
    if (desc->kind == SILT_DESCRIPTION_TTY
        || desc->kind == SILT_DESCRIPTION_PTY_SLAVE) {
        NevaServiceResult ev = sys_service_call(
            desc->handle, PTY_SLAVE_RPC_DUP_STATE_EVENT, 0, 0, 0, 0,
            NEVA_DEADLINE_INFINITE);
        return (ev.status == NEVA_STATUS_OK && ev.handle) ? ev.handle : 0;
    }
    if (desc->kind == SILT_DESCRIPTION_PTY_MASTER) {
        NevaServiceResult ev = sys_service_call(
            desc->handle, PTY_MASTER_RPC_DUP_STATE_EVENT, 0, 0, 0, 0,
            NEVA_DEADLINE_INFINITE);
        return (ev.status == NEVA_STATUS_OK && ev.handle) ? ev.handle : 0;
    }
    if (desc->kind == SILT_DESCRIPTION_SOCKET) {
        return silt_socket_dup_wait_event();
    }
    return 0;
}
