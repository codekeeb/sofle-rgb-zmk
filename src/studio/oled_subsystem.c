/*
 * SPDX-License-Identifier: MIT
 *
 * CODEKEEB: the customer's own picture for the right screen, over ZMK
 * Studio's RPC.
 *
 * The web sends the whole picture here (the left half) and then asks to
 * apply it. The right half can only be reached through split behaviors,
 * eight bytes at a time, so a work queue of its own feeds them slowly:
 * keys and RGB share that link. The other half checks a CRC before it
 * changes anything on screen (zmk-nice-oled, behavior_oled_image.c).
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <zmk/behavior.h>
#include <zmk/split/central.h>
#include <zmk/studio/rpc.h>

#include <nice_oled/oled_image.h>

/* src/studio/diag_subsystem.c */
bool codekeeb_peripheral_connected(void);

#define OLED_RESPONSE(type, ...) ZMK_RPC_RESPONSE(keymap, type, __VA_ARGS__)

#define CHUNK_BYTES 6
#define CHUNKS (NICE_OLED_IMAGE_FRAME_BYTES / CHUNK_BYTES)
#define PASSES 2 /* the link has no acknowledgement: everything goes twice */
#define COMMITS 2
#define PACE_MS 20
/* ZMK waits 100 ms for room in its queue and then drops the oldest
 * message. A call that slow means some of the last ones were lost. */
#define DROPPED_MS 95
#define QUEUE_LEN CONFIG_ZMK_SPLIT_BLE_CENTRAL_SPLIT_RUN_QUEUE_SIZE
#define MAX_REWINDS 100

BUILD_ASSERT(NICE_OLED_IMAGE_FRAME_BYTES % CHUNK_BYTES == 0);

enum { OLED_IDLE, OLED_SENDING, OLED_SENT, OLED_FAILED };

static atomic_t status = ATOMIC_INIT(OLED_IDLE);
static struct nice_oled_image_info next_image;
static uint32_t step;
static uint32_t rewinds;

K_THREAD_STACK_DEFINE(oled_q_stack, 1536);
/* Shared with color_subsystem.c. */
struct k_work_q codekeeb_relay_q;

static void send_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(send_work, send_cb);

static void relay(uint32_t param1, uint32_t param2) {
    struct zmk_behavior_binding binding = {
        .behavior_dev = "oledimg",
        .param1 = param1,
        .param2 = param2,
    };
    struct zmk_behavior_binding_event event = {
        .position = 0,
        .timestamp = k_uptime_get(),
    };

    zmk_split_central_invoke_behavior(0, &binding, event, true);
}

static void send_cb(struct k_work *work) {
    uint32_t chunks = next_image.count * CHUNKS;
    uint32_t data_steps = chunks * PASSES;

    if (!codekeeb_peripheral_connected() || rewinds > MAX_REWINDS) {
        atomic_set(&status, OLED_FAILED);
        return;
    }

    if (step >= data_steps + COMMITS) {
        nice_oled_image_commit(&next_image);
        atomic_set(&status, OLED_SENT);
        return;
    }

    int64_t start = k_uptime_get();

    if (step < data_steps) {
        uint32_t chunk = step % chunks;
        uint8_t data[CHUNK_BYTES];

        nice_oled_image_read(chunk * CHUNK_BYTES, data, sizeof(data));
        relay(((chunk / CHUNKS) << 28) | ((chunk % CHUNKS) << 16) | sys_get_le16(&data[0]),
              sys_get_le32(&data[2]));
    } else {
        relay(BIT(31) | ((uint32_t)next_image.count << 24) | next_image.frame_ms, next_image.crc);
    }

    if (k_uptime_get() - start >= DROPPED_MS) {
        uint32_t back = QUEUE_LEN + 1;

        step = step > back ? step - back : 0;
        rewinds++;
        k_work_schedule_for_queue(&codekeeb_relay_q, &send_work, K_MSEC(PACE_MS * 10));
        return;
    }

    step++;
    /* The other half needs a moment to check the picture and save it. */
    k_work_schedule_for_queue(&codekeeb_relay_q, &send_work,
                              K_MSEC(step > data_steps ? PACE_MS * 15 : PACE_MS));
}

static zmk_studio_Response set_oled_chunk(const zmk_studio_Request *req) {
    const zmk_keymap_SetOledChunkRequest *r = &req->subsystem.keymap.request_type.set_oled_chunk;

    if (atomic_get(&status) == OLED_SENDING) {
        return OLED_RESPONSE(set_oled_chunk, false);
    }

    return OLED_RESPONSE(set_oled_chunk,
                         nice_oled_image_write(r->offset, r->data.bytes, r->data.size) == 0);
}

static zmk_studio_Response apply_oled(const zmk_studio_Request *req) {
    const zmk_keymap_ApplyOledRequest *r = &req->subsystem.keymap.request_type.apply_oled;

    if (atomic_get(&status) == OLED_SENDING) {
        return OLED_RESPONSE(apply_oled, zmk_keymap_ApplyOledResponse_APPLY_OLED_RESP_BUSY);
    }

    if (r->count > 0 && (r->frame_ms < 50 || r->frame_ms > 10000 || r->count > UINT8_MAX ||
                         !nice_oled_image_check((uint8_t)r->count, r->crc))) {
        return OLED_RESPONSE(apply_oled, zmk_keymap_ApplyOledResponse_APPLY_OLED_RESP_INVALID);
    }

    if (!codekeeb_peripheral_connected()) {
        return OLED_RESPONSE(apply_oled, zmk_keymap_ApplyOledResponse_APPLY_OLED_RESP_NO_HALF);
    }

    next_image = (struct nice_oled_image_info){
        .count = (uint8_t)r->count,
        .frame_ms = (uint16_t)r->frame_ms,
        .crc = r->crc,
    };
    step = 0;
    rewinds = 0;
    atomic_set(&status, OLED_SENDING);
    k_work_schedule_for_queue(&codekeeb_relay_q, &send_work, K_NO_WAIT);

    return OLED_RESPONSE(apply_oled, zmk_keymap_ApplyOledResponse_APPLY_OLED_RESP_OK);
}

static zmk_studio_Response get_oled(const zmk_studio_Request *req) {
    zmk_keymap_OledState state = zmk_keymap_OledState_init_zero;
    struct nice_oled_image_info image = nice_oled_image_info_get();

    state.available = true;
    state.width = NICE_OLED_IMAGE_W;
    state.height = NICE_OLED_IMAGE_H;
    state.max_frames = NICE_OLED_IMAGE_MAX_FRAMES;
    state.count = image.count;
    state.crc = image.crc;
    state.status = atomic_get(&status);
    if (state.status == OLED_SENDING) {
        uint32_t total = next_image.count * CHUNKS * PASSES + COMMITS;

        state.progress = MIN(step * 100 / total, 99);
    }

    return OLED_RESPONSE(get_oled, state);
}

static int oled_init(void) {
    /* Below the keyboard's own threads: it may block on the link. */
    k_work_queue_start(&codekeeb_relay_q, oled_q_stack, K_THREAD_STACK_SIZEOF(oled_q_stack),
                       K_LOWEST_APPLICATION_THREAD_PRIO, NULL);
    return 0;
}

SYS_INIT(oled_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

ZMK_RPC_SUBSYSTEM_HANDLER(keymap, set_oled_chunk, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(keymap, apply_oled, ZMK_STUDIO_RPC_HANDLER_SECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(keymap, get_oled, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
