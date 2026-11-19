// X11 half of editor embedding. Its own file because xcb.h can't be included next to windows.h;
// built as plain native code and linked into the host.
#include <cstdlib>
#include <xcb/xcb.h>

static xcb_connection_t* conn() {
    static xcb_connection_t* c = xcb_connect(nullptr, nullptr);
    return c && !xcb_connection_has_error(c) ? c : nullptr;
}

// Reparent a Wine window into the DAW's window and announce it with XEMBED_EMBEDDED_NOTIFY.
// From then on Wine (>= 9.22) tracks the window's real on-screen position by itself, so mouse
// coordinates and popup menus land where they should. Returns once the X server has delivered
// both events to Wine's own connection.
bool x_embed(unsigned child, unsigned parent) {
    xcb_connection_t* c = conn();
    if (!c) return false;
    auto atom = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, 7, "_XEMBED"), nullptr);
    xcb_reparent_window(c, child, parent, 0, 0);
    xcb_client_message_event_t ev{};
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = child;
    ev.type = atom ? atom->atom : 0;
    ev.data.data32[1] = 0; // XEMBED_EMBEDDED_NOTIFY
    ev.data.data32[3] = parent;
    xcb_send_event(c, 0, child, XCB_EVENT_MASK_NO_EVENT, (const char*)&ev);
    xcb_map_window(c, child); // an XEmbed client only flags itself XEMBED_MAPPED; mapping is the embedder's job
    free(atom);
    free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), nullptr)); // round trip = sync
    return true;
}

// Wine asks its embedder for keyboard focus over XEmbed, which DAWs don't speak, so take it directly.
void x_focus(unsigned win) {
    xcb_connection_t* c = conn();
    if (!c) return;
    xcb_set_input_focus(c, XCB_INPUT_FOCUS_PARENT, win, XCB_CURRENT_TIME);
    xcb_flush(c);
}

// Tell Wine where its embedded window really is on screen. Wine follows later moves of the DAW
// window by itself, but nothing tells it the position it starts at, and a wrong position means
// every click lands offset. A synthetic ConfigureNotify carries root coordinates, which Wine takes
// as the truth. Cheap enough to poll: it only sends when the position changed (or force is set).
void x_sync_pos(unsigned win, bool force) {
    static int last_x, last_y;
    xcb_connection_t* c = conn();
    if (!c) return;
    auto g = xcb_get_geometry_reply(c, xcb_get_geometry(c, win), nullptr);
    auto t = g ? xcb_translate_coordinates_reply(c, xcb_translate_coordinates(c, win, g->root, 0, 0), nullptr) : nullptr;
    if (t && (force || t->dst_x != last_x || t->dst_y != last_y)) {
        xcb_configure_notify_event_t ev{};
        ev.response_type = XCB_CONFIGURE_NOTIFY;
        ev.event = ev.window = win;
        ev.x = last_x = t->dst_x;
        ev.y = last_y = t->dst_y;
        ev.width = g->width;
        ev.height = g->height;
        xcb_send_event(c, 0, win, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char*)&ev);
        xcb_flush(c);
    }
    free(g);
    free(t);
}
