/* Opt-in, bounded UIKit hit targets for the offline QEMU smoke crawler.
 * Read attached window trees on the snapshot main-thread tick. Only roles
 * and geometry leave the guest, never field text or arbitrary labels. */
static int g_crawl_ui;

static const char *crawl_label_role(void *v, const char *getter) {
    const char *s = snap_trace_cstr(snap_read_id(v, snap_sel(getter)));
    const char *dismiss[] = {"Don't Allow", "Don’t Allow", "Not Now", "Not now", "Later", "Skip", "Dismiss", "Cancel", "Close"};
    for (unsigned i = 0; s && i < sizeof(dismiss) / sizeof(*dismiss); i++)
        if (snap_cstr_eq(s, dismiss[i])) return "dismiss";
    if (s && (snap_cstr_eq(s, "Next") || snap_cstr_eq(s, "Use YouTube signed out"))) return "next";
    return s && snap_cstr_eq(s, "Back") ? "back" : NULL;
}

static int crawl_descends(void *v, void *parent) {
    return v && parent && (v == parent || msg_bool_id(v, snap_sel("isDescendantOfView:"), parent));
}

static void snap_crawl_dump(const snap_win_entry_t *wins, uint32_t count, snap_rect_t bounds, uint64_t now) {
    static uint64_t previous;
    if (now - previous < 1500000000ULL) return;
    previous = now;
    void *base = wins[0].win;
    void *(*hit_test)(void *, void *, snap_point_t, void *) = g_syms.objc_msgSend;
    snap_rect_t (*convert)(void *, void *, snap_rect_t, void *) = g_syms.objc_msgSend;
    void *to = snap_sel("convertRect:toView:"), *sub = snap_sel("subviews");
    void *tab = g_syms.objc_getClass("UITabBar"), *control = g_syms.objc_getClass("UIControl");
    void *label = g_syms.objc_getClass("UILabel"), *table = g_syms.objc_getClass("UITableViewCell");
    void *cell = g_syms.objc_getClass("UICollectionViewCell"), *indicator = g_syms.objc_getClass("UIActivityIndicatorView");
    unsigned emitted = 0;
    for (uint32_t wi = count; wi && emitted < 40; wi--) {
        snap_tree_node_t nodes[192] = {{wins[wi-1].win, -1, 0}};
        unsigned used = 1;
        int cut = 0;
        for (unsigned i = 0; i < used && emitted < 40; i++) {
            void *view = nodes[i].obj;
            if (msg_bool(view, g_syms.sel_isHidden) || msg_f64(view, g_syms.sel_alpha) < 0.01) continue;
            snap_tree_children(nodes, &used, 192, i, sub, &cut);
            const char *role = NULL;
            if (snap_is_kind_of(view, indicator) && msg_bool(view, snap_sel("isAnimating"))) role = "spinner";
            else if (snap_is_kind_of(view, control)) {
                if (!msg_bool(view, snap_sel("isEnabled"))) continue;
                role = crawl_label_role(view, "currentTitle");
                if (!role) role = crawl_label_role(view, "accessibilityLabel");
                for (int j = nodes[i].parent; !role && j >= 0; j = nodes[j].parent)
                    if (snap_is_kind_of(nodes[j].obj, tab)) role = "tab";
            } else if (snap_is_kind_of(view, table) || snap_is_kind_of(view, cell)) role = "row";
            else if (snap_is_kind_of(view, label)) role = crawl_label_role(view, "text");
            if (!role) continue;
            snap_rect_t r = convert(view, to, msg_rect(view, g_syms.sel_bounds), base);
            snap_point_t p = {r.origin.x + r.size.width * .5, r.origin.y + r.size.height * .5};
            if (!(r.size.width > 1 && r.size.height > 1 && p.x >= bounds.origin.x && p.y >= bounds.origin.y &&
                  p.x < bounds.origin.x + bounds.size.width && p.y < bounds.origin.y + bounds.size.height)) continue;
            if (!snap_cstr_eq(role, "spinner")) {
                void *hit = NULL;
                for (uint32_t w = count; w && !hit; w--) {
                    void *window = wins[w-1].win;
                    snap_rect_t probe = {p, {1, 1}};
                    hit = hit_test(window, snap_sel("hitTest:withEvent:"), convert(base, to, probe, window).origin, NULL);
                }
                if (!crawl_descends(hit, view) && !(snap_is_kind_of(view, label) && crawl_descends(view, hit) &&
                    hit != base && hit != wins[wi-1].win)) continue;
            }
            snap_tree_record_t rec = {.n = 0};
            tree_num(&rec, "[crawl-ui] sample=", now / 1000000ULL);
            tree_text(&rec, " role="); tree_text(&rec, role);
            tree_text(&rec, " rect10="); tree_rect_value10(&rec, r);
            tree_write(&rec);
            emitted++;
        }
    }
    snap_tree_record_t end = {.n = 0};
    tree_num(&end, "[crawl-ui] end=", now / 1000000ULL);
    tree_num(&end, " frames=", g_frame_no);
    tree_text(&end, " bounds10="); tree_rect_value10(&end, bounds);
    tree_num(&end, " targets=", emitted);
    tree_write(&end);
}
