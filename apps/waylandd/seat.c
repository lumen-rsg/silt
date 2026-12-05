#include "waylandd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static const char* const g_us_keymap_parts[] = {
    "xkb_keymap {\n"
    "  xkb_keycodes \"silt\" {\n"
    "    minimum = 8;\n"
    "    maximum = 120;\n"
    "    <ESC>  = 9;\n"
    "    <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14;\n"
    "    <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19;\n"
    "    <AE11> = 20; <AE12> = 21; <BKSP> = 22;\n"
    "    <TAB>  = 23;\n"
    "    <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28;\n"
    "    <AD06> = 29; <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33;\n"
    "    <AD11> = 34; <AD12> = 35; <RTRN> = 36;\n"
    "    <LCTL> = 37;\n"
    "    <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42;\n"
    "    <AC06> = 43; <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47;\n"
    "    <AC11> = 48; <TLDE> = 49;\n"
    "    <LFSH> = 50; <BKSL> = 51;\n"
    "    <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56;\n"
    "    <AB06> = 57; <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61;\n"
    "    <RTSH> = 62;\n"
    "    <LALT> = 64; <SPCE> = 65; <CAPS> = 66;\n"
    "    <UP>   = 111; <LEFT> = 113; <RGHT> = 114; <DOWN> = 116;\n"
    "  };\n",
    "  xkb_types \"silt\" {\n"
    "    virtual_modifiers NumLock;\n"
    "    type \"ONE_LEVEL\" {\n"
    "      modifiers = none;\n"
    "      level_name[Level1] = \"Any\";\n"
    "    };\n"
    "    type \"TWO_LEVEL\" {\n"
    "      modifiers = Shift;\n"
    "      map[Shift] = Level2;\n"
    "      level_name[Level1] = \"Base\";\n"
    "      level_name[Level2] = \"Shift\";\n"
    "    };\n"
    "    type \"ALPHABETIC\" {\n"
    "      modifiers = Shift+Lock;\n"
    "      map[Shift] = Level2;\n"
    "      map[Lock] = Level2;\n"
    "      level_name[Level1] = \"Base\";\n"
    "      level_name[Level2] = \"Caps\";\n"
    "    };\n"
    "  };\n"
    "  xkb_compatibility \"silt\" {\n"
    "    interpret Shift_L { action = SetMods(modifiers=Shift); };\n"
    "    interpret Shift_R { action = SetMods(modifiers=Shift); };\n"
    "    interpret Control_L { action = SetMods(modifiers=Control); };\n"
    "    interpret Alt_L { action = SetMods(modifiers=Mod1); };\n"
    "    interpret Caps_Lock { action = LockMods(modifiers=Lock); };\n"
    "    interpret Any+AnyOf(all) { action = SetMods(modifiers=modMapMods); };\n"
    "  };\n",
    "  xkb_symbols \"silt\" {\n"
    "    key <ESC>  { [ Escape ] };\n"
    "    key <AE01> { type=\"TWO_LEVEL\", [ 1, exclam ] };\n"
    "    key <AE02> { type=\"TWO_LEVEL\", [ 2, at ] };\n"
    "    key <AE03> { type=\"TWO_LEVEL\", [ 3, numbersign ] };\n"
    "    key <AE04> { type=\"TWO_LEVEL\", [ 4, dollar ] };\n"
    "    key <AE05> { type=\"TWO_LEVEL\", [ 5, percent ] };\n"
    "    key <AE06> { type=\"TWO_LEVEL\", [ 6, asciicircum ] };\n"
    "    key <AE07> { type=\"TWO_LEVEL\", [ 7, ampersand ] };\n"
    "    key <AE08> { type=\"TWO_LEVEL\", [ 8, asterisk ] };\n"
    "    key <AE09> { type=\"TWO_LEVEL\", [ 9, parenleft ] };\n"
    "    key <AE10> { type=\"TWO_LEVEL\", [ 0, parenright ] };\n"
    "    key <AE11> { type=\"TWO_LEVEL\", [ minus, underscore ] };\n"
    "    key <AE12> { type=\"TWO_LEVEL\", [ equal, plus ] };\n"
    "    key <BKSP> { [ BackSpace ] };\n"
    "    key <TAB>  { [ Tab ] };\n"
    "    key <AD01> { type=\"ALPHABETIC\", [ q, Q ] };\n"
    "    key <AD02> { type=\"ALPHABETIC\", [ w, W ] };\n"
    "    key <AD03> { type=\"ALPHABETIC\", [ e, E ] };\n"
    "    key <AD04> { type=\"ALPHABETIC\", [ r, R ] };\n"
    "    key <AD05> { type=\"ALPHABETIC\", [ t, T ] };\n"
    "    key <AD06> { type=\"ALPHABETIC\", [ y, Y ] };\n"
    "    key <AD07> { type=\"ALPHABETIC\", [ u, U ] };\n"
    "    key <AD08> { type=\"ALPHABETIC\", [ i, I ] };\n"
    "    key <AD09> { type=\"ALPHABETIC\", [ o, O ] };\n"
    "    key <AD10> { type=\"ALPHABETIC\", [ p, P ] };\n"
    "    key <AD11> { type=\"TWO_LEVEL\", [ bracketleft, braceleft ] };\n"
    "    key <AD12> { type=\"TWO_LEVEL\", [ bracketright, braceright ] };\n"
    "    key <RTRN> { [ Return ] };\n"
    "    key <LCTL> { [ Control_L ] };\n",
    "    key <AC01> { type=\"ALPHABETIC\", [ a, A ] };\n"
    "    key <AC02> { type=\"ALPHABETIC\", [ s, S ] };\n"
    "    key <AC03> { type=\"ALPHABETIC\", [ d, D ] };\n"
    "    key <AC04> { type=\"ALPHABETIC\", [ f, F ] };\n"
    "    key <AC05> { type=\"ALPHABETIC\", [ g, G ] };\n"
    "    key <AC06> { type=\"ALPHABETIC\", [ h, H ] };\n"
    "    key <AC07> { type=\"ALPHABETIC\", [ j, J ] };\n"
    "    key <AC08> { type=\"ALPHABETIC\", [ k, K ] };\n"
    "    key <AC09> { type=\"ALPHABETIC\", [ l, L ] };\n"
    "    key <AC10> { type=\"TWO_LEVEL\", [ semicolon, colon ] };\n"
    "    key <AC11> { type=\"TWO_LEVEL\", [ apostrophe, quotedbl ] };\n"
    "    key <TLDE> { type=\"TWO_LEVEL\", [ grave, asciitilde ] };\n"
    "    key <LFSH> { [ Shift_L ] };\n"
    "    key <BKSL> { type=\"TWO_LEVEL\", [ backslash, bar ] };\n"
    "    key <AB01> { type=\"ALPHABETIC\", [ z, Z ] };\n"
    "    key <AB02> { type=\"ALPHABETIC\", [ x, X ] };\n"
    "    key <AB03> { type=\"ALPHABETIC\", [ c, C ] };\n"
    "    key <AB04> { type=\"ALPHABETIC\", [ v, V ] };\n"
    "    key <AB05> { type=\"ALPHABETIC\", [ b, B ] };\n"
    "    key <AB06> { type=\"ALPHABETIC\", [ n, N ] };\n"
    "    key <AB07> { type=\"ALPHABETIC\", [ m, M ] };\n"
    "    key <AB08> { type=\"TWO_LEVEL\", [ comma, less ] };\n"
    "    key <AB09> { type=\"TWO_LEVEL\", [ period, greater ] };\n"
    "    key <AB10> { type=\"TWO_LEVEL\", [ slash, question ] };\n"
    "    key <RTSH> { [ Shift_R ] };\n"
    "    key <LALT> { [ Alt_L ] };\n"
    "    key <SPCE> { [ space ] };\n"
    "    key <CAPS> { [ Caps_Lock ] };\n"
    "    key <UP>   { [ Up ] };\n"
    "    key <LEFT> { [ Left ] };\n"
    "    key <RGHT> { [ Right ] };\n"
    "    key <DOWN> { [ Down ] };\n"
    "    modifier_map Shift { <LFSH>, <RTSH> };\n"
    "    modifier_map Control { <LCTL> };\n"
    "    modifier_map Mod1 { <LALT> };\n"
    "    modifier_map Lock { <CAPS> };\n"
    "  };\n"
    "};\n",
};

static void remove_link_on_destroy(struct wl_resource* resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

static void kbd_release(struct wl_client* client,
                        struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_keyboard_interface g_keyboard_impl = {
    .release = kbd_release,
};

static void ptr_set_cursor(struct wl_client* client,
                           struct wl_resource* resource,
                           uint32_t serial, struct wl_resource* surface,
                           int32_t hotspot_x, int32_t hotspot_y) {
    (void)client; (void)resource; (void)serial;
    (void)surface; (void)hotspot_x; (void)hotspot_y;
}

static void ptr_release(struct wl_client* client,
                        struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_pointer_interface g_pointer_impl = {
    .set_cursor = ptr_set_cursor,
    .release = ptr_release,
};

static void send_modifiers_to(WaylanddSeat* seat, struct wl_resource* kbd_res,
                              uint32_t serial) {
    uint32_t depressed = xkb_state_serialize_mods(
        seat->xkb_state, XKB_STATE_MODS_DEPRESSED);
    uint32_t latched = xkb_state_serialize_mods(
        seat->xkb_state, XKB_STATE_MODS_LATCHED);
    uint32_t locked = xkb_state_serialize_mods(
        seat->xkb_state, XKB_STATE_MODS_LOCKED);
    uint32_t group = xkb_state_serialize_layout(
        seat->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
    wl_keyboard_send_modifiers(kbd_res, serial, depressed, latched, locked,
                               group);
}

static void seat_get_pointer(struct wl_client* client,
                             struct wl_resource* resource, uint32_t id) {
    WaylanddSeat* seat = wl_resource_get_user_data(resource);
    struct wl_resource* ptr_res = wl_resource_create(
        client, &wl_pointer_interface, wl_resource_get_version(resource), id);
    if (!ptr_res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    wl_list_insert(seat->pointer_resources.prev,
                   wl_resource_get_link(ptr_res));
    wl_resource_set_implementation(
        ptr_res, &g_pointer_impl, seat, remove_link_on_destroy);
}

static void seat_get_keyboard(struct wl_client* client,
                              struct wl_resource* resource, uint32_t id) {
    WaylanddSeat* seat = wl_resource_get_user_data(resource);
    uint32_t ver = (uint32_t)wl_resource_get_version(resource);
    struct wl_resource* kbd_res = wl_resource_create(
        client, &wl_keyboard_interface, (int)ver, id);
    if (!kbd_res) {
        wl_resource_post_no_memory(resource);
        return;
    }
    wl_list_insert(seat->keyboard_resources.prev,
                   wl_resource_get_link(kbd_res));
    wl_resource_set_implementation(
        kbd_res, &g_keyboard_impl, seat, remove_link_on_destroy);

    if (seat->keymap_fd >= 0) {
        wl_keyboard_send_keymap(
            kbd_res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
            seat->keymap_fd, seat->keymap_size);
    }
    if (ver >= 4U) {
        wl_keyboard_send_repeat_info(kbd_res, 25, 400);
    }
    if (seat->kbd_focus
        && wl_resource_get_client(seat->kbd_focus->resource) == client) {
        uint32_t serial = wl_display_next_serial(seat->comp->display);
        struct wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(kbd_res, serial, seat->kbd_focus->resource,
                               &keys);
        wl_array_release(&keys);
        send_modifiers_to(seat, kbd_res, serial);
    }
}

static void seat_get_touch(struct wl_client* client,
                           struct wl_resource* resource, uint32_t id) {
    (void)client; (void)id;
    wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_METHOD,
                           "touch not supported");
}

static void seat_release(struct wl_client* client,
                         struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_seat_interface g_seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch,
    .release = seat_release,
};

static void bind_seat(struct wl_client* client, void* data,
                      uint32_t version, uint32_t id) {
    WaylanddCompositor* comp = (WaylanddCompositor*)data;
    uint32_t v = version < 5U ? version : 5U;
    struct wl_resource* res = wl_resource_create(
        client, &wl_seat_interface, (int)v, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_list_insert(comp->seat.seat_resources.prev, wl_resource_get_link(res));
    wl_resource_set_implementation(
        res, &g_seat_impl, &comp->seat, remove_link_on_destroy);
    wl_seat_send_capabilities(
        res, WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);
    if (v >= 2U) wl_seat_send_name(res, "seat0");
}

int waylandd_seat_init(WaylanddCompositor* comp) {
    WaylanddSeat* seat = &comp->seat;
    seat->comp = comp;
    seat->keymap_fd = -1;
    seat->ptr_x = (int32_t)(comp->width / 2U);
    seat->ptr_y = (int32_t)(comp->height / 2U);
    wl_list_init(&seat->seat_resources);
    wl_list_init(&seat->keyboard_resources);
    wl_list_init(&seat->pointer_resources);

    size_t text_len = 0;
    size_t part_count = sizeof(g_us_keymap_parts) / sizeof(g_us_keymap_parts[0]);
    for (size_t i = 0; i < part_count; i++) {
        text_len += strlen(g_us_keymap_parts[i]);
    }
    size_t len = text_len + 1U;
    int fd = memfd_create("waylandd-keymap", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)len) < 0) {
        close(fd);
        return -1;
    }
    char* map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }
    size_t off = 0;
    for (size_t i = 0; i < part_count; i++) {
        size_t plen = strlen(g_us_keymap_parts[i]);
        memcpy(map + off, g_us_keymap_parts[i], plen);
        off += plen;
    }
    map[off] = '\0';

    seat->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES);
    if (!seat->xkb_ctx) {
        munmap(map, len);
        close(fd);
        return -1;
    }
    seat->xkb_keymap = xkb_keymap_new_from_string(
        seat->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, len);
    if (!seat->xkb_keymap) {
        close(fd);
        return -1;
    }
    seat->xkb_state = xkb_state_new(seat->xkb_keymap);
    if (!seat->xkb_state) {
        close(fd);
        return -1;
    }
    seat->keymap_fd = fd;
    seat->keymap_size = (uint32_t)len;

    if (!wl_global_create(comp->display, &wl_seat_interface, 5,
                          comp, bind_seat)) {
        return -1;
    }
    return 0;
}

void waylandd_seat_set_kbd_focus(WaylanddSeat* seat, WaylanddSurface* surface) {
    if (seat->kbd_focus == surface) return;
    uint32_t serial = wl_display_next_serial(seat->comp->display);
    if (seat->kbd_focus) {
        struct wl_client* old_client =
            wl_resource_get_client(seat->kbd_focus->resource);
        struct wl_resource* res;
        wl_resource_for_each(res, &seat->keyboard_resources) {
            if (wl_resource_get_client(res) == old_client) {
                wl_keyboard_send_leave(res, serial, seat->kbd_focus->resource);
            }
        }
    }
    seat->kbd_focus = surface;
    if (surface) {
        struct wl_client* new_client =
            wl_resource_get_client(surface->resource);
        struct wl_array keys;
        wl_array_init(&keys);
        struct wl_resource* res;
        wl_resource_for_each(res, &seat->keyboard_resources) {
            if (wl_resource_get_client(res) == new_client) {
                wl_keyboard_send_enter(res, serial, surface->resource, &keys);
                send_modifiers_to(seat, res, serial);
            }
        }
        wl_array_release(&keys);
    }
}

void waylandd_seat_handle_event(WaylanddSeat* seat, uint16_t type,
                                uint16_t code, int32_t value) {
    uint32_t now_ms = waylandd_backend_uptime_ms(seat->comp);
    if (type == WAYLANDD_EV_KEY) {
        if (code == WAYLANDD_BTN_LEFT || code == WAYLANDD_BTN_RIGHT
            || code == WAYLANDD_BTN_MIDDLE) {
            uint32_t state = value ? WL_POINTER_BUTTON_STATE_PRESSED
                                   : WL_POINTER_BUTTON_STATE_RELEASED;
            uint32_t serial = wl_display_next_serial(seat->comp->display);
            if (value && code == WAYLANDD_BTN_LEFT) {
                WaylanddToplevel* hit = waylandd_toplevel_at(
                    seat->comp, seat->ptr_x, seat->ptr_y);
                if (hit) waylandd_focus_toplevel(seat->comp, hit);
            }
            if (seat->ptr_focus) {
                struct wl_client* cl =
                    wl_resource_get_client(seat->ptr_focus->resource);
                struct wl_resource* res;
                wl_resource_for_each(res, &seat->pointer_resources) {
                    if (wl_resource_get_client(res) == cl) {
                        wl_pointer_send_button(res, serial, now_ms, code,
                                               state);
                        if (wl_resource_get_version(res) >= 5) {
                            wl_pointer_send_frame(res);
                        }
                    }
                }
            }
            return;
        }

        enum xkb_key_direction dir =
            value ? XKB_KEY_DOWN : XKB_KEY_UP;
        (void)xkb_state_update_key(seat->xkb_state, (xkb_keycode_t)(code + 8U),
                                   dir);
        if (seat->kbd_focus) {
            uint32_t serial = wl_display_next_serial(seat->comp->display);
            uint32_t kstate = value ? WL_KEYBOARD_KEY_STATE_PRESSED
                                    : WL_KEYBOARD_KEY_STATE_RELEASED;
            struct wl_client* cl =
                wl_resource_get_client(seat->kbd_focus->resource);
            struct wl_resource* res;
            wl_resource_for_each(res, &seat->keyboard_resources) {
                if (wl_resource_get_client(res) == cl) {
                    wl_keyboard_send_key(res, serial, now_ms, code, kstate);
                    send_modifiers_to(seat, res, serial);
                }
            }
        }
        return;
    }

    if (type == WAYLANDD_EV_REL) {
        if (code == WAYLANDD_REL_X) {
            seat->ptr_x += value;
            if (seat->ptr_x < 0) seat->ptr_x = 0;
            if (seat->ptr_x >= (int32_t)seat->comp->width) {
                seat->ptr_x = (int32_t)seat->comp->width - 1;
            }
            seat->comp->dirty = 1;
        } else if (code == WAYLANDD_REL_Y) {
            seat->ptr_y += value;
            if (seat->ptr_y < 0) seat->ptr_y = 0;
            if (seat->ptr_y >= (int32_t)seat->comp->height) {
                seat->ptr_y = (int32_t)seat->comp->height - 1;
            }
            seat->comp->dirty = 1;
        }
        WaylanddToplevel* hit = waylandd_toplevel_at(
            seat->comp, seat->ptr_x, seat->ptr_y);
        WaylanddSurface* target = (hit && hit->xdg_surface)
            ? hit->xdg_surface->surface : NULL;
        uint32_t serial = wl_display_next_serial(seat->comp->display);
        if (target != seat->ptr_focus) {
            if (seat->ptr_focus) {
                struct wl_client* old_cl =
                    wl_resource_get_client(seat->ptr_focus->resource);
                struct wl_resource* res;
                wl_resource_for_each(res, &seat->pointer_resources) {
                    if (wl_resource_get_client(res) == old_cl) {
                        wl_pointer_send_leave(res, serial,
                                              seat->ptr_focus->resource);
                    }
                }
            }
            seat->ptr_focus = target;
            if (target && hit) {
                struct wl_client* new_cl =
                    wl_resource_get_client(target->resource);
                wl_fixed_t sx = wl_fixed_from_int(seat->ptr_x - hit->x);
                wl_fixed_t sy = wl_fixed_from_int(seat->ptr_y - hit->y);
                struct wl_resource* res;
                wl_resource_for_each(res, &seat->pointer_resources) {
                    if (wl_resource_get_client(res) == new_cl) {
                        wl_pointer_send_enter(res, serial, target->resource,
                                              sx, sy);
                    }
                }
            }
        }
        if (target && hit) {
            struct wl_client* cl = wl_resource_get_client(target->resource);
            wl_fixed_t sx = wl_fixed_from_int(seat->ptr_x - hit->x);
            wl_fixed_t sy = wl_fixed_from_int(seat->ptr_y - hit->y);
            struct wl_resource* res;
            wl_resource_for_each(res, &seat->pointer_resources) {
                if (wl_resource_get_client(res) == cl) {
                    if (code == WAYLANDD_REL_WHEEL) {
                        wl_pointer_send_axis(
                            res, now_ms, WL_POINTER_AXIS_VERTICAL_SCROLL,
                            wl_fixed_from_int(value * 10));
                    } else {
                        wl_pointer_send_motion(res, now_ms, sx, sy);
                    }
                    if (wl_resource_get_version(res) >= 5) {
                        wl_pointer_send_frame(res);
                    }
                }
            }
        }
    }
}

void waylandd_seat_cleanup(WaylanddSeat* seat) {
    if (seat->keymap_fd >= 0) {
        close(seat->keymap_fd);
        seat->keymap_fd = -1;
    }
    if (seat->xkb_state) xkb_state_unref(seat->xkb_state);
    if (seat->xkb_keymap) xkb_keymap_unref(seat->xkb_keymap);
    if (seat->xkb_ctx) xkb_context_unref(seat->xkb_ctx);
}
