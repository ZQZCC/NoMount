/*
 * nm.c - NoMount CLI Userspace Tool
 */
#include "nm.h"
#include <sys/file.h>

/* --- MAIN --- */
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--try-lock")) {
        if (!flock(STDIN_FILENO, LOCK_EX | LOCK_NB)) return 0;
        return errno == EWOULDBLOCK ? 1 : 2;
    }

    int exit_code = 1;
    struct nm_io io = { 0 };
    struct nm_args args;
    parse_arguments(argc, argv, &args);

    if (args.action == ACTION_MODULE_LIST) {
        exit_code = cmd_module_list(&io, &args);
        goto do_exit;
    }
    if (args.action == ACTION_MODULE_LOAD || args.action == ACTION_MODULE_UNLOAD) {
        exit_code = cmd_module_load_or_unload(&io, &args, args.action == ACTION_MODULE_LOAD);
        goto do_exit;
    }

    int p_count = 0, needs_cwd = 0;
    if (argc >= 2) {
        for (int i = args.data_start_idx; i < argc; i++) {
            if (argv[i][0] == '/') { argv[p_count++] = argv[i]; }
            else if (strcmp(argv[i], "--uid") == 0) {
                unsigned int uid = 0;
                if (i + 1 >= argc || nm_parse_uid(argv[++i], &uid)) {
                    print_literal("nm: invalid --uid value\n");
                    goto do_exit;
                }
                args.target_uid = uid;
                args.target_uid_end = uid;
            }
            else if (strcmp(argv[i], "--uid-range") == 0) {
                const char *s = i + 1 < argc ? argv[++i] : "";
                if (strcmp(s, "all") == 0) {
                    args.target_uid = 0;
                    args.target_uid_end = 0xFFFFFFFFU;
                } else if (parse_uid_range(s, &args.target_uid, &args.target_uid_end)) {
                    print_literal("nm: invalid --uid-range value\n");
                    goto do_exit;
                }
            }
            else if (strcmp(argv[i], "--uid-excluded") == 0) {
                if (i + 1 >= argc || parse_uid_range(argv[++i], &args.deny_start, &args.deny_end)) {
                    print_literal("nm: invalid --uid-excluded value\n");
                    goto do_exit;
                }
            }
            else if (strcmp(argv[i], "--json") == 0 || strcmp(argv[i], "json") == 0) { args.is_json = 1; }
            else if (strcmp(argv[i], "--whiteout") == 0) { args.flags |= NM_FLAG_WHITEOUT; }
            else if (strcmp(argv[i], "--opaque") == 0) { args.flags |= NM_FLAG_OPAQUE; }
            else { needs_cwd = 1; argv[p_count++] = argv[i]; }
        }
    }

    switch (args.action) {
        case ACTION_RULE_ADD:
        case ACTION_RULE_DEL: {
            if (args.action == ACTION_RULE_ADD && (args.flags & NM_FLAG_WHITEOUT) && (args.flags & NM_FLAG_OPAQUE)) {
                print_literal("nm: --whiteout and --opaque flags are mutually exclusive\n");
                goto do_exit;
            }
            if (args.deny_start || args.deny_end) {
                if (!args.deny_start || !args.deny_end) {
                    print_literal("nm: --uid-excluded requires a valid range\n");
                    goto do_exit;
                }
                if (args.deny_start < args.target_uid || args.deny_end > args.target_uid_end) {
                    print_literal("nm: --uid-excluded must be inside --uid / --uid-range\n");
                    goto do_exit;
                }
            }
            int step = (args.action == ACTION_RULE_ADD && !(args.flags & NM_FLAG_WHITEOUT)) ? 2 : 1;
            if (!p_count) { exit_code = 0; goto do_exit; }
            if (p_count % step) { print_literal("nm: paths must be supplied in <vpath> <rpath> pairs\n"); goto do_exit; }

            const char *cwd = "/";
            if (needs_cwd && !(cwd = getcwd(io.cwd, PATH_MAX))) {
                exit_code = nm_error("getcwd", -errno);
                goto do_exit;
            }

            exit_code = 0;
            io.req.cmd = (args.action == ACTION_RULE_DEL) ? NM_CMD_DEL_RULE : NM_CMD_ADD_RULE;
            io.req.flags = 0;
            io.req.in_len = 0;
            for (int i = 0; i + step - 1 < p_count; i += step) {
                int rc = nm_queue_rule(&io, &args, args.flags, cwd, argv[i], step == 2 ? argv[i + 1] : NULL);
                exit_code |= rc == -E2BIG ? 3 : rc < 0;
            }
            exit_code |= nm_flush_rules(&io) < 0;
            break;
        }

        case ACTION_UID_ADD:
        case ACTION_UID_DEL: {
            if (p_count < 1 || nm_io_ensure(&io, (unsigned int)p_count * (unsigned int)sizeof(unsigned int)))
                goto do_exit;
            for (int i = 0; i < p_count; i++) {
                unsigned int uid = 0;
                if (nm_parse_uid(argv[i], &uid)) {
                    print_literal("nm: invalid uid value\n");
                    goto do_exit;
                }
                memcpy(io.buf + (unsigned int)i * sizeof(uid), &uid, sizeof(uid));
            }
            io.req.cmd = (args.action == ACTION_UID_ADD) ? NM_CMD_ADD_UID : NM_CMD_DEL_UID;
            io.req.flags = 0;
            io.req.in_len = (unsigned int)p_count * (unsigned int)sizeof(unsigned int);
            exit_code = (nm_send_req(&io) < 0);
            break;
        }

        case ACTION_BLOCK_ISOLATED_UIDS: {
            if (p_count == 0) {
                exit_code = (nm_fetch_snapshot(&io, NM_CMD_GET_ISOLATED_STATE, 2) < 0);
                if (exit_code == 0 && io.req.out_len > 0)
                    print_strn(io.buf, io.req.out_len);
            } else {
                io.req.cmd = NM_CMD_BLOCK_ISOLATED_UIDS;
                io.req.in_len = 0;
                if (strcmp(argv[0], "on") == 0 || strcmp(argv[0], "1") == 0) {
                    io.req.flags = 1;
                } else if (strcmp(argv[0], "off") == 0 || strcmp(argv[0], "0") == 0) {
                    io.req.flags = 0;
                } else {
                    goto do_exit;
                }
                exit_code = (nm_send_req(&io) < 0);
            }
            break;
        }

        case ACTION_CLEAR_ALL:
        case ACTION_RULE_CLEAR:
        case ACTION_UID_CLEAR: {
            io.req.cmd = (args.action == ACTION_CLEAR_ALL) ? NM_CMD_CLEAR_ALL :
                         (args.action == ACTION_RULE_CLEAR) ? NM_CMD_CLEAR_RULES : NM_CMD_CLEAR_UIDS;
            io.req.flags = 0;
            io.req.in_len = 0;
            exit_code = (nm_send_req(&io) < 0);
            break;
        }

        case ACTION_VERSION: {
            if (nm_fetch_snapshot(&io, NM_CMD_GET_VERSION, 64) == 0) {
                print_strn(io.buf, io.req.out_len);
                print_literal("\n");
                exit_code = 0;
            }
            break;
        }

        case ACTION_RULE_LIST:
        case ACTION_UID_LIST: {
            struct nm_output output = { io.cwd, 0, STDOUT_FILENO };
            int is_uids = (args.action == ACTION_UID_LIST);
            if (is_uids) args.is_json = 1;
            if (args.is_json) list_print_literal(&output, "[\n");
            int offset = 2;

            exit_code = (nm_fetch_snapshot(&io, is_uids ? NM_CMD_GET_UIDS : NM_CMD_GET_LIST, is_uids ? 64 : NM_INIT_BUF_CAP) < 0);
            if (!exit_code && io.req.out_len > 0) {
                char *data = io.buf;
                unsigned int pos = 0;
                while (pos < io.req.out_len) {
                    if (is_uids) {
                        unsigned int uid = 0;
                        if (io.req.out_len - pos < sizeof(uid)) break;
                        memcpy(&uid, data + pos, sizeof(uid));
                        pos += sizeof(uid);
                        if (offset == 0) list_print_literal(&output, ",\n");
                        list_print_literal(&output, "  "); list_print_uint(&output, uid);
                        offset = 0;
                    } else {
                        struct nm_rule_hdr h;
                        if (io.req.out_len - pos < sizeof(h)) break;
                        memcpy(&h, data + pos, sizeof(h));
                        pos += sizeof(h);
                        if ((unsigned long long)h.v_len + h.r_len > io.req.out_len - pos) break;

                        char *v = data + pos; pos += h.v_len;
                        char *r = data + pos; pos += h.r_len;
                        int is_white_flag   = (h.flags & NM_FLAG_WHITEOUT);
                        int is_virtual_dir  = (h.flags & NM_FLAG_VIRTUAL_DIR);
                        int is_opaque       = (h.flags & NM_FLAG_OPAQUE);

                        if (args.is_json) {
                            list_print_literal_offset(&output, ",\n  {\n    \"virtual\": \"", offset); offset = 0;
                            list_print_json_strn(&output, v, h.v_len);
                            if (is_white_flag) list_print_literal(&output, "\",\n    \"whiteout\": true");
                            else if (is_virtual_dir) list_print_literal(&output, "\",\n    \"virtual_dir\": true");
                            else {
                                list_print_literal(&output, "\",\n    \"real\": \""); list_print_json_strn(&output, r, h.r_len); list_print_literal(&output, "\"");
                                if (is_opaque) list_print_literal(&output, ",\n    \"opaque\": true");
                            }
                            if (h.uid || h.uid_end || h.deny_start || h.deny_end) {
                                if (h.uid == 0 && h.uid_end == 0) list_print_literal(&output, ",\n    \"default\": true");
                                else {
                                    list_print_literal(&output, ",\n    \"uid\": "); list_print_uint(&output, h.uid);
                                    list_print_literal(&output, ",\n    \"uid_end\": "); list_print_uint(&output, h.uid_end);
                                }
                                if (h.deny_start) {
                                    list_print_literal(&output, ",\n    \"deny_start\": "); list_print_uint(&output, h.deny_start);
                                    list_print_literal(&output, ",\n    \"deny_end\": "); list_print_uint(&output, h.deny_end);
                                }
                            }
                            list_print_literal(&output, "\n  }");
                        } else {
                            list_print_strn(&output, v, h.v_len);
                            if (is_white_flag) list_print_literal(&output, " (whiteout)");
                            else if (is_virtual_dir) list_print_literal(&output, " (virtual dir)");
                            else {
                                list_print_literal(&output, " -> "); list_print_strn(&output, r, h.r_len);
                                if (is_opaque) list_print_literal(&output, " (opaque)");
                            }
                            if (h.uid || h.uid_end) {
                                list_print_literal(&output, " [UID: ");
                                if (h.uid == h.uid_end) list_print_uint(&output, h.uid);
                                else { list_print_uint(&output, h.uid); list_print_literal(&output, "-"); list_print_uint(&output, h.uid_end); }
                                if (h.deny_start) {
                                    list_print_literal(&output, " excl ");
                                    if (h.deny_start == h.deny_end) list_print_uint(&output, h.deny_start);
                                    else { list_print_uint(&output, h.deny_start); list_print_literal(&output, "-"); list_print_uint(&output, h.deny_end); }
                                }
                                list_print_literal(&output, "]");
                            }
                            list_print_literal(&output, "\n");
                        }
                    }
                }
            }

            if (args.is_json) list_print_literal(&output, "\n]\n");
            list_flush(&output);
            break;
        }

        case ACTION_NONE:
        default: {
            print_literal(
                "usage: nm <cmd>\n"
                "  rule add [--whiteout|--opaque] [--uid u|--uid-range a-b|all] [--uid-excluded c-d] <vpath> [rpath]\n"
                "  rule del [same uid opts] <vpath> | rule list [--json] | rule clear\n"
                "  module load|unload <dir> [--targets=...] | module list [--json] [--only=...]\n"
                "  uid add|del <uid>... | uid list | uid clear | uid block_isolated [on|off]\n"
                "  clear [all|rules|uid] | version\n"
            );
            break;
        }
    }

do_exit:
    free(io.buf);
    return exit_code;
}
