#include "RKNativeIPC.h"
#include <sys/mman.h>
#include <stdio.h>
#include <string.h>

bool RKNativeConnect(RKNativeConnection *client, const char *role)
{
    memset(client, 0, sizeof(*client));
    client->connection = xpc_connection_create_mach_service(RKNativeService, NULL, XPC_CONNECTION_MACH_SERVICE_PRIVILEGED);
    if (!client->connection) return false;
    xpc_connection_set_event_handler(client->connection, ^(xpc_object_t event) {
        (void)event;
    });
    xpc_connection_resume(client->connection);
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(request, "role", role);
    xpc_dictionary_set_uint64(request, "protocol", RKNativeProtocol);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(client->connection, request);
    xpc_release(request);
    if (reply && xpc_get_type(reply) == XPC_TYPE_DICTIONARY) {
        xpc_object_t region = xpc_dictionary_get_value(reply, "region");
        if (region && xpc_get_type(region) == XPC_TYPE_SHMEM) {
            void *mapped = NULL;
            client->mappedSize = xpc_shmem_map(region, &mapped);
            if (client->mappedSize >= sizeof(RKNativeMemory)) {
                client->memory = mapped;
                if (client->memory->protocol != RKNativeProtocol) {
                    munmap(mapped, client->mappedSize);
                    client->memory = NULL;
                    client->mappedSize = 0;
                }
            }
        }
    }
    if (reply) xpc_release(reply);
    if (!client->memory) {
        RKNativeDisconnect(client);
        return false;
    }
    return true;
}

void RKNativeDisconnect(RKNativeConnection *client)
{
    if (client->memory) munmap(client->memory, client->mappedSize);
    if (client->connection) {
        xpc_connection_cancel(client->connection);
        xpc_release(client->connection);
    }
    memset(client, 0, sizeof(*client));
}
