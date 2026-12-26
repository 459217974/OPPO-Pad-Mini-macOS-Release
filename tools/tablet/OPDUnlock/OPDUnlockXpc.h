// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Mach service of opd-unlockd. A message holds one JSON request in "request", its reply the JSON answer in "response".
//
// The kernel attaches the audit token of the sender to every message, so the caller is known for each request.
//
// Compiled into opd-unlockd, OPDTouchControl and tests/unlock_peer_host_test.mm.

#pragma once

#import <Foundation/Foundation.h>
#include <bsm/libbsm.h>
#include <xpc/xpc.h>
#include <functional>
#include <string>

// Exported by libxpc, not declared in the SDK.
extern "C" void xpc_dictionary_get_audit_token(xpc_object_t message, audit_token_t *token);

namespace opd_unlock_sys {

// Also the key under MachServices in org.unixnu.opd-unlockd.plist.
static constexpr const char *kMachService = "org.unixnu.opd-unlockd";
static constexpr size_t kMaxRequest = 16384;

using RequestHandler = std::function<std::string(std::string &request, const audit_token_t &sender)>;

// Answers requests on `listener`. Connections are served in parallel; `failed` is called when the listener is unusable.
inline void serveXpc(xpc_connection_t listener, RequestHandler handler, void (^failed)(const char *why)) {
    // The listener lives as long as the process: under ARC the caller's temporary is released when this returns, and a
    // listener whose last reference goes is invalidated, so the Mach service would answer nobody.
    static xpc_connection_t kept;
    kept = listener;
    (void)kept;
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
        if (xpc_get_type(event) != XPC_TYPE_CONNECTION) {
            if (xpc_get_type(event) == XPC_TYPE_ERROR) failed(xpc_dictionary_get_string(event, XPC_ERROR_KEY_DESCRIPTION));
            return;
        }
        xpc_connection_t peer = static_cast<xpc_connection_t>(event);
        xpc_connection_set_target_queue(peer, queue);
        __weak xpc_connection_t weakPeer = peer;
        xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
            xpc_connection_t connection = weakPeer;
            if (!connection || xpc_get_type(message) != XPC_TYPE_DICTIONARY) return;
            const char *text = xpc_dictionary_get_string(message, "request");
            xpc_object_t reply = xpc_dictionary_create_reply(message);
            if (!text || !reply || strnlen(text, kMaxRequest + 1) > kMaxRequest) {
                xpc_connection_cancel(connection);
                return;
            }
            audit_token_t sender = {};
            xpc_dictionary_get_audit_token(message, &sender);
            std::string request = text;
            std::string response = handler(request, sender);
            xpc_dictionary_set_string(reply, "response", response.c_str());
            xpc_connection_send_message(connection, reply);
            (void)memset_s(request.data(), request.size(), 0, request.size());
            (void)memset_s(response.data(), response.size(), 0, response.size());
        });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
}

enum class XpcResult {
    Answered,
    NoAnswer,
    NoService, // nothing provides the Mach service
};

// Sends one request on `connection`, which must not have been resumed yet, and closes it.
inline XpcResult requestOverXpc(xpc_connection_t connection, const std::string &request, double timeoutSec, std::string &response) {
    response.clear();
    xpc_connection_set_event_handler(connection, ^(xpc_object_t) {});
    xpc_connection_resume(connection);
    xpc_object_t message = xpc_dictionary_create(nullptr, nullptr, 0);
    xpc_dictionary_set_string(message, "request", request.c_str());
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block xpc_object_t reply = nil;
    xpc_connection_send_message_with_reply(connection, message, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                                           ^(xpc_object_t object) {
        reply = object;
        dispatch_semaphore_signal(done);
    });
    const long late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(timeoutSec * NSEC_PER_SEC)));
    xpc_connection_cancel(connection);
    if (late != 0) return XpcResult::NoAnswer;
    if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY) {
        const char *text = xpc_dictionary_get_string(reply, "response");
        if (!text) return XpcResult::NoAnswer;
        response = text;
        return XpcResult::Answered;
    }
    return reply == XPC_ERROR_CONNECTION_INVALID ? XpcResult::NoService : XpcResult::NoAnswer;
}

} // namespace opd_unlock_sys
