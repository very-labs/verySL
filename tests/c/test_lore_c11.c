#include <lore.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    lore_store_t store;
    lore_address_t address;
    int complete, items, code;
} events;

static void receive(const lore_event_t* e, uint64_t user) {
    events* result = (events*)(uintptr_t)user;
    switch (e->tag) {
    case LORE_EVENT_STORAGE_OPENED:
        result->store.handle_id = e->storage_opened.handle_id;
        break;
    case LORE_EVENT_STORAGE_PUT_ITEM_COMPLETE:
        result->address = e->storage_put_item_complete.address;
        result->code = e->storage_put_item_complete.error.error_code;
        ++result->items;
        break;
    case LORE_EVENT_STORAGE_GET_ITEM_COMPLETE:
        result->code = e->storage_get_item_complete.error.error_code;
        ++result->items;
        break;
    case LORE_EVENT_COMPLETE:
        result->complete++;
        if (e->complete.status) result->code = e->complete.status;
        break;
    default: break;
    }
}

#define REQUIRE(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(void) {
    lore_global_args_t globals = {0};
    events result = {0};
    lore_event_callback_config_t cb = {(uintptr_t)&result, receive};
    lore_storage_open_args_t open = {0};
    open.in_memory = 1;
    REQUIRE(lore_storage_open(&globals, &open, cb) == 0);
    REQUIRE(result.store.handle_id && result.complete == 1 && !result.code);

    const uint8_t payload[] = {10, 20, 0, 40, 50};
    lore_storage_put_item_t put = {0};
    put.partition.data[0] = 1;
    put.data.ptr = payload;
    put.data.len = sizeof payload;
    lore_storage_put_args_t write = {result.store, {&put, 1}};
    REQUIRE(lore_storage_put(&globals, &write, cb) == 0);
    REQUIRE(result.complete == 2 && result.items == 1 && !result.code);

    uint8_t bytes[4] = {0, 0, 0, 99};
    lore_storage_get_item_t get = {0};
    get.partition = put.partition;
    get.address = result.address;
    get.offset = 1;
    get.length = 3;
    get.data_out.ptr = bytes;
    get.data_out.len = 3;
    lore_storage_get_args_t read = {result.store, {&get, 1}};
    REQUIRE(lore_storage_get(&globals, &read, cb) == 0);
    REQUIRE(result.complete == 3 && result.items == 2 && !result.code);
    REQUIRE(!memcmp(bytes, payload + 1, 3) && bytes[3] == 99);
    get.data_out.len = 2;
    (void)lore_storage_get(&globals, &read, cb);
    REQUIRE(result.complete == 4 && result.items == 3 && result.code == LORE_ERROR_CODE_OVERSIZED);
    result.code = 0;
    lore_storage_close_args_t close = {0};
    close.handle = result.store;
    REQUIRE(lore_storage_close(&globals, &close, cb) == 0 && result.complete == 5 && !result.code);
    return lore_shutdown() != 0;
}
