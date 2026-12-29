#include "RKNativeIPC.h"
#include <SystemConfiguration/SystemConfiguration.h>
#include <dispatch/dispatch.h>
#include <pwd.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>

static xpc_object_t sharedRegion;
static RKNativeMemory *memory;
static xpc_connection_t driverPeer;
static xpc_connection_t bridgePeer;

static bool authorized(xpc_connection_t peer, bool driver)
{
    uid_t consoleUID = (uid_t)-1;
    gid_t consoleGID;
    CFStringRef user = SCDynamicStoreCopyConsoleUser(NULL, &consoleUID, &consoleGID);
    if (user) CFRelease(user);
    uid_t peerUID = xpc_connection_get_euid(peer);
    if (driver) {
        struct passwd *audio = getpwnam("_coreaudiod");
        return peerUID == 0 || (audio && peerUID == audio->pw_uid) ||
               (consoleUID != (uid_t)-1 && consoleUID != 0 && peerUID == consoleUID);
    }
    return consoleUID != (uid_t)-1 && consoleUID != 0 && peerUID == consoleUID;
}

static void peerEvent(xpc_connection_t peer, xpc_object_t event)
{
    if (xpc_get_type(event) == XPC_TYPE_ERROR) {
        if (event != XPC_ERROR_CONNECTION_INVALID) return;
        if (driverPeer == peer) {
            atomic_store(&memory->driverRunning, false);
            xpc_release(driverPeer);
            driverPeer = NULL;
        }
        if (bridgePeer == peer) {
            atomic_store(&memory->bridgeConnected, false);
            xpc_release(bridgePeer);
            bridgePeer = NULL;
        }
        return;
    }
    if (xpc_get_type(event) != XPC_TYPE_DICTIONARY) return;
    xpc_object_t reply = xpc_dictionary_create_reply(event);
    if (!reply) return;
    const char *role = xpc_dictionary_get_string(event, "role");
    bool driver = role && strcmp(role, "driver") == 0;
    bool bridge = role && strcmp(role, "bridge") == 0;
    if ((driver || bridge) && xpc_dictionary_get_uint64(event, "protocol") == RKNativeProtocol &&
        authorized(peer, driver)) {
        xpc_connection_t *slot = driver ? &driverPeer : &bridgePeer;
        if (!*slot || *slot == peer) {
            if (!*slot) { *slot = peer; xpc_retain(peer); }
            xpc_dictionary_set_value(reply, "region", sharedRegion);
        } else xpc_dictionary_set_string(reply, "error", "Role already connected");
    } else xpc_dictionary_set_string(reply, "error", "Access denied or protocol mismatch");
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
}

int main(void)
{
    const size_t page = (size_t)getpagesize();
    const size_t length = (sizeof(*memory) + page - 1) / page * page;
    memory = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (memory == MAP_FAILED) return 1;
    memset(memory, 0, length);
    memory->protocol = RKNativeProtocol;
    atomic_init(&memory->requestedRate, RKAudioRate);
    atomic_init(&memory->streamingRate, 0);
    atomic_init(&memory->bridgeConnected, false);
    atomic_init(&memory->driverRunning, false);
    atomic_init(&memory->lastCaptureReadNS, 0);
    RKAudioRingInit(&memory->capture);
    RKAudioRingInit(&memory->playback);
    sharedRegion = xpc_shmem_create(memory, length);
    if (!sharedRegion) return 2;
    dispatch_queue_t queue = dispatch_queue_create("org.rigkontrol2.audio-broker", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = xpc_connection_create_mach_service(RKNativeService, queue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) return 3;
    xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
        if (xpc_get_type(event) != XPC_TYPE_CONNECTION) return;
        xpc_connection_t peer = (xpc_connection_t)event;
        xpc_connection_set_target_queue(peer, queue);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t message) { peerEvent(peer, message); });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}
