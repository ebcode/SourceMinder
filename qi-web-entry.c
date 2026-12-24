/*
 * qi-web-entry.c -- Browser/WASM bridge for the qi query tool.
 *
 * NO sqlite3 linked.  JS owns the DB (@sqlite.org/sqlite-wasm).
 * This module builds SQL and formats qi-style output from raw result rows.
 *
 * Exports:
 *   qi_web_build(command)            -> build-info string (SQL, patterns, limit)
 *   qi_web_format(build_info, rows_tsv, total, shown) -> formatted qi output
 *   qi_web_format_breakdown(tsv)     -> "Results CTX Totals: ..." + Tip line
 *   qi_web_format_files(tsv, shown, total) -> file list + "Found N files"
 *   qi_web_free_result(ptr)          -> free a result string
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>

#include <emscripten.h>
#include "query-index-web.h"
#include "shared/sql_builder.h"
#include "shared-web/toc-web.h"
#include "shared-web/source-render-web.h"

/* Forward declarations for sqlite3 shim (defined in query-index-web.c, linked together) */
char *sqlite3_mprintf(const char *fmt, ...);
void sqlite3_free(void *ptr);

/* Output accumulator shared with toc-web.c and source-render-web.c. */
#include "web_output.h"

/* -- Tokenizer (mirrors html/app.js tokenizeCommand) -- */

static char **tokenize(const char *input, int *out_count) {
    int cap = 8;
    char **tokens = malloc((size_t)cap * sizeof(char *));
    if (!tokens) { *out_count = 0; return NULL; }
    int count = 0;

    const char *p = input;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;

        char quote = 0;
        char buf[4096];
        int bi = 0;

        if (*p == '"' || *p == '\'') {
            quote = *p++;
        }

        while (*p) {
            if (quote) {
                if (*p == '\\' && p[1]) { buf[bi++] = p[1]; p += 2; continue; }
                if (*p == quote) { p++; break; }
                buf[bi++] = *p++;
            } else {
                if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') break;
                if (*p == '\\' && p[1]) { buf[bi++] = p[1]; p += 2; continue; }
                buf[bi++] = *p++;
            }
            if (bi >= 4095) break;
        }
        buf[bi] = '\0';

        if (count >= cap) {
            cap *= 2;
            char **nt = realloc(tokens, (size_t)cap * sizeof(char *));
            if (!nt) { *out_count = count; return tokens; }
            tokens = nt;
        }
        tokens[count++] = strdup(buf);
    }

    *out_count = count;
    return tokens;
}

static void free_tokens(char **tokens, int count) {
    for (int i = 0; i < count; i++) free(tokens[i]);
    free(tokens);
}

/* -- Context alias mapping (mirrors html/app.js CONTEXT_ALIASES) -- */

/* -- Command parser -- */

typedef struct {
    char *values[MAX_CONTEXT_TYPES];
    int count;
    int show;
} WebColFilter;

typedef struct {
    WebColFilter parent;
    WebColFilter scope;
    WebColFilter ns;    /* namespace */
    WebColFilter modifier;
    WebColFilter clue;
    WebColFilter type;
    WebColFilter definition;
    WebColFilter parent_type;  /* virtual: --parent-type, no backing column */
} WebColFlags;

typedef struct {
    char *patterns[MAX_PATTERNS];
    int pattern_count;
    char *includes[MAX_CONTEXT_TYPES];
    int include_count;
    char *excludes[MAX_CONTEXT_TYPES];
    int exclude_count;
    char *files[MAX_CONTEXT_TYPES];
    int file_count;
    int definition; /* -1=none, 0=usage, 1=def */
    int limit;
    int verbose;
    int compact;
    int debug;
    char *column_names[MAX_CONTEXT_TYPES];
    int column_count;
    WebColFlags cf;
    int line_range;               /* -1=none, 0=and-same-line, >0=and-with-range */
    char *within_symbols[MAX_PATTERNS];  /* --within symbols */
    int within_count;
    int error;
    char *error_msg;
    int error_msg_malloced;  /* 1 if error_msg was strdup'd and must be freed */
    int help;   /* --help / -h: show help text */
    int list_types;   /* --list-types: show context-type table */
    int version;   /* --version: show version info */
    int oom;    /* set when any strdup fails during parsing */
    int toc_mode;
    int files_mode;      /* --files: show only unique file paths */
    int expand;          /* -e/--expand: expand full definitions */
    int context_before;  /* -B / -C: lines of context before each match */
    int context_after;   /* -A / -C: lines of context after each match */
    int raw;             /* --raw: bare source only, suppress all framing */
    int limit_per_file; /* --limit-per-file: max matches shown per file */
    int quiet;           /* -q/--quiet: drop banner/footer/rule chrome; keep header + rows */
    /* First grep-style alternation split, for the educational warning (mirrors
     * AltWarning in query-index.c); alt_original stays NULL if none occurred. */
    char *alt_original;      /* the offending term as entered, e.g. "Renew\|Session" */
    char *alt_alternatives;  /* its split terms re-quoted and space-joined: 'Renew' 'Session' */
    const char *alt_sep;     /* the separator form the user typed: "\\|" or "|" */
} WebCommand;

static void free_col_filter(WebColFilter *f) {
    for (int i = 0; i < f->count; i++) free(f->values[i]);
    f->count = 0;
    f->show = 0;
}

/* Allocate a copy of s; on failure, mark the command as OOM and return NULL.
 * Wrapped strdup calls in parse_command pass through here so a single NULL
 * check at the done: label catches all allocation failures without
 * littering individual NULL checks everywhere. */
static char *cmd_strdup(WebCommand *cmd, const char *s) {
    char *p = strdup(s);
    if (!p) cmd->oom = 1;
    return p;
}

/* Set an error message on the command.  error_msg_malloced tracks whether
 * the pointer came from strdup and must be freed. */
#define SET_CMD_ERROR(cmd, s) do { \
    (cmd)->error = 1; \
    (cmd)->error_msg = strdup(s); \
    (cmd)->error_msg_malloced = 1; \
} while(0)

/* Split a term on the alternation operator '|' (the grep-ism '\|' is also
 * accepted).  Mirrors split_alternation() in query-index.c, but allocates via
 * cmd_strdup so an allocation failure marks the command OOM instead of
 * exiting.  Writes up to max_out newly-allocated segments into out[] and
 * returns the count; empty segments produced by a leading, trailing, or
 * doubled separator are dropped.  The caller owns and must free each segment. */
static int split_alternation_web(WebCommand *cmd, const char *term,
                                 char *out[], int max_out) {
    int count = 0;
    const char *seg_start = term;
    const char *p = term;
    while (count < max_out) {
        int sep_len = 0;
        if (p[0] == '\\' && p[1] == '|') {
            sep_len = 2;
        } else if (p[0] == '|') {
            sep_len = 1;
        }
        if (sep_len > 0 || *p == '\0') {
            size_t len = (size_t)(p - seg_start);
            if (len > 0) {
                char seg[SYMBOL_MAX_LENGTH];
                if (len >= sizeof(seg)) {
                    len = sizeof(seg) - 1;
                }
                memcpy(seg, seg_start, len);
                seg[len] = '\0';
                out[count] = cmd_strdup(cmd, seg);
                if (out[count]) count++;
            }
            if (*p == '\0') {
                break;
            }
            p += sep_len;
            seg_start = p;
        } else {
            p++;
        }
    }
    return count;
}

/* Capture warning data for the first split term only (keep the message focused
 * on one example), mirroring capture_alt_warning() in query-index.c.  Echoes
 * the separator form the user actually typed. */
static void capture_alt_warning_web(WebCommand *cmd, const char *original,
                                    char *const segs[], int nseg) {
    if (cmd->alt_original != NULL) {
        return;  /* already captured an earlier term */
    }
    cmd->alt_sep = strstr(original, "\\|") ? "\\|" : "|";
    cmd->alt_original = cmd_strdup(cmd, original);

    /* Build "'seg0' 'seg1' ...": two quotes per term, a space between, plus NUL. */
    size_t cap = 1;
    for (int i = 0; i < nseg; i++) {
        cap += strlen(segs[i]) + 3;
    }
    char *buf = malloc(cap);
    if (!buf) {
        cmd->oom = 1;
        return;
    }
    size_t pos = 0;
    for (int i = 0; i < nseg; i++) {
        pos += (size_t)snprintf(buf + pos, cap - pos, "%s'%s'", i ? " " : "", segs[i]);
    }
    cmd->alt_alternatives = buf;
}

static void free_command(WebCommand *cmd) {
    for (int i = 0; i < cmd->pattern_count; i++) free(cmd->patterns[i]);
    for (int i = 0; i < cmd->include_count; i++) free(cmd->includes[i]);
    for (int i = 0; i < cmd->exclude_count; i++) free(cmd->excludes[i]);
    for (int i = 0; i < cmd->file_count; i++) free(cmd->files[i]);
    for (int i = 0; i < cmd->column_count; i++) free(cmd->column_names[i]);
    for (int i = 0; i < cmd->within_count; i++) free(cmd->within_symbols[i]);
    if (cmd->error_msg_malloced) free(cmd->error_msg);
    free(cmd->alt_original);
    free(cmd->alt_alternatives);
    free_col_filter(&cmd->cf.parent);
    free_col_filter(&cmd->cf.scope);
    free_col_filter(&cmd->cf.ns);
    free_col_filter(&cmd->cf.modifier);
    free_col_filter(&cmd->cf.clue);
    free_col_filter(&cmd->cf.type);
    free_col_filter(&cmd->cf.definition);
    free_col_filter(&cmd->cf.parent_type);
    memset(cmd, 0, sizeof(*cmd));
    cmd->definition = -1;
    cmd->limit = 0;  /* 0 = unlimited, matching the native CLI default (limit=0) */
    cmd->line_range = -1;
    cmd->toc_mode = 0;
}

static int is_flag(const char *token) {
    return token[0] == '-';
}

/* Parse values for a column filter flag.  Always sets show=1, then
 * collects any following non-flag tokens as filter values.  Each value is
 * split on grep-style alternation 'A|B' into separate OR'd values. */
static void parse_col_flag_values(WebColFilter *cf, char **tokens, int tc, int *i,
                                   WebCommand *cmd) {
    cf->show = 1;
    while (*i + 1 < tc && !is_flag(tokens[*i + 1])) {
        (*i)++;
        char *fsegs[MAX_CONTEXT_TYPES];
        int fnseg = split_alternation_web(cmd, tokens[*i], fsegs, MAX_CONTEXT_TYPES);
        if (fnseg > 1) capture_alt_warning_web(cmd, tokens[*i], fsegs, fnseg);
        for (int fs = 0; fs < fnseg; fs++) {
            if (cf->count < MAX_CONTEXT_TYPES)
                cf->values[cf->count++] = fsegs[fs];
            else
                free(fsegs[fs]);
        }
    }
}

/* Parse the optional NUM after -A/-B/-C: an integer in [0, MAXIMUM_CONTEXT_RANGE],
 * or DEFAULT_CONTEXT_RANGE when absent (mirrors the native CLI).  Consumes the
 * number token when present.  On an invalid/out-of-range value, sets the command
 * error and returns -1. */
static int parse_context_value(char **tokens, int tc, int *i, WebCommand *cmd) {
    if (*i + 1 < tc && !is_flag(tokens[*i + 1])) {
        const char *arg = tokens[*i + 1];
        int valid = (arg[0] != '\0');
        for (int ci = 0; arg[ci]; ci++)
            if (!isdigit((unsigned char)arg[ci])) { valid = 0; break; }
        if (!valid) {
            SET_CMD_ERROR(cmd, "context flag requires a non-negative integer (0-100).");
            return -1;
        }
        int val = atoi(arg);
        if (val > MAXIMUM_CONTEXT_RANGE) {
            SET_CMD_ERROR(cmd, "context value cannot exceed 100.");
            return -1;
        }
        (*i)++;
        return val;
    }
    return DEFAULT_CONTEXT_RANGE;
}

static WebCommand parse_command(const char *input) {
    WebCommand cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.definition = -1;
    cmd.limit = 0;  /* 0 = unlimited, matching the native CLI default (limit=0) */
    cmd.compact = 1;
    cmd.line_range = -1;

    int tc = 0;
    char **tokens = tokenize(input, &tc);
    if (!tokens || tc == 0) {
        cmd.error = 1;
        SET_CMD_ERROR(&cmd, "Empty command.");
        return cmd;
    }

    /* The leading "qi" is mandatory: the command list mirrors a real qi
     * invocation, so the first token must name the program. */
    if (strcmp(tokens[0], "qi") != 0 && strcmp(tokens[0], "query-index") != 0) {
        SET_CMD_ERROR(&cmd, "Commands must start with 'query-index', or 'qi'. Example: qi malloc -f foo.c");
        goto done;
    }
    int i = 1;

    while (i < tc) {
        const char *t = tokens[i];

        if (!is_flag(t)) {
            /* Split grep-style alternation 'A|B' (or 'A\|B') into separate OR'd terms. */
            char *segs[MAX_PATTERNS];
            int nseg = split_alternation_web(&cmd, t, segs, MAX_PATTERNS);
            if (nseg > 1) capture_alt_warning_web(&cmd, t, segs, nseg);
            for (int s = 0; s < nseg; s++) {
                if (cmd.pattern_count >= MAX_PATTERNS) {
                    for (int r = s; r < nseg; r++) free(segs[r]);
                    cmd.error = 1;
                    SET_CMD_ERROR(&cmd, "Too many patterns.");
                    goto done;
                }
                cmd.patterns[cmd.pattern_count++] = segs[s];
            }
            i++;
            continue;
        }

        if (strcmp(t, "--def") == 0) {
            cmd.definition = 1;
            cmd.cf.definition.show = 1;
            i++;
            continue;
        }
        if (strcmp(t, "--usage") == 0) {
            cmd.definition = 0;
            cmd.cf.definition.show = 1;
            i++;
            continue;
        }
        if (strcmp(t, "-v") == 0 || strcmp(t, "--verbose") == 0) {
            cmd.verbose = 1;
            i++;
            continue;
        }
        if (strcmp(t, "--compact") == 0) {
            cmd.compact = 1;
            i++;
            continue;
        }
        if (strcmp(t, "--full") == 0) {
            /* --full turns off compact mode: full column headers (SYMBOL,
             * CONTEXT) and full context names (FUNCTION).  Mirrors native
             * query-index.c, which sets compact=0 on --full. */
            cmd.compact = 0;
            i++;
            continue;
        }
        if (strcmp(t, "--debug") == 0) {
            cmd.debug = 1;
            i++;
            continue;
        }
        if (strcmp(t, "--toc") == 0) {
            cmd.toc_mode = 1;
            i++;
            continue;
        }
        if (strcmp(t, "--files") == 0) {
            cmd.files_mode = 1;
            i++;
            continue;
        }
        if (strcmp(t, "--and") == 0) {
            if (cmd.pattern_count < 2) {
                cmd.error = 1;
                SET_CMD_ERROR(&cmd, "--and requires at least 2 search patterns. Example: qi malloc free --and 10");
                goto done;
            }
            if (i + 1 < tc && !is_flag(tokens[i + 1])) {
                /* Validate the range argument is numeric */
                const char *arg = tokens[i + 1];
                int valid = 1;
                for (int ci = 0; arg[ci]; ci++) {
                    if (!isdigit((unsigned char)arg[ci])) { valid = 0; break; }
                }
                if (!valid) {
                    cmd.error = 1;
                    SET_CMD_ERROR(&cmd, "--and range must be a positive integer.");
                    goto done;
                }
                cmd.line_range = atoi(arg);
                if (cmd.line_range < 0) cmd.line_range = 0;
                i += 2;
            } else {
                cmd.line_range = 0;
                i++;
            }
            continue;
        }
        if (strcmp(t, "-w") == 0 || strcmp(t, "--within") == 0) {
            i++;
            while (i < tc && !is_flag(tokens[i])) {
                if (cmd.within_count < MAX_PATTERNS) {
                    cmd.within_symbols[cmd.within_count++] = cmd_strdup(&cmd, tokens[i]);
                }
                i++;
            }
            continue;
        }

        if (strcmp(t, "--columns") == 0) {
            i++;
            while (i < tc && !is_flag(tokens[i])) {
                if (cmd.column_count < MAX_CONTEXT_TYPES) {
                    cmd.column_names[cmd.column_count++] = cmd_strdup(&cmd, tokens[i]);
                }
                i++;
            }
            continue;
        }

        if (strcmp(t, "--limit") == 0 || strcmp(t, "-l") == 0) {
            if (i + 1 >= tc) {
                cmd.error = 1;
                SET_CMD_ERROR(&cmd, "--limit requires a number.");
                goto done;
            }
            {
                const char *arg = tokens[i + 1];
                int valid = 1;
                for (int ci = 0; arg[ci]; ci++) {
                    if (!isdigit((unsigned char)arg[ci])) { valid = 0; break; }
                }
                if (!valid) {
                    cmd.error = 1;
                    SET_CMD_ERROR(&cmd, "--limit must be a positive integer.");
                    goto done;
                }
                cmd.limit = atoi(arg);
            }
            /* limit 0 = unlimited, matching the native CLI (which accepts
             * `--limit 0` and rejects only negatives).  Negatives are already
             * rejected above by the digit-only check, so cmd.limit >= 0 here. */
            i += 2;
            continue;
        }

        if (strcmp(t, "--limit-per-file") == 0 || strcmp(t, "-lpf") == 0) {
            if (i + 1 >= tc) {
                cmd.error = 1;
                SET_CMD_ERROR(&cmd, "--limit-per-file requires a number.");
                goto done;
            }
            {
                const char *arg = tokens[i + 1];
                int valid = 1;
                for (int ci = 0; arg[ci]; ci++) {
                    if (!isdigit((unsigned char)arg[ci])) { valid = 0; break; }
                }
                if (!valid || atoi(arg) <= 0) {
                    cmd.error = 1;
                    SET_CMD_ERROR(&cmd, "--limit-per-file must be a positive integer.");
                    goto done;
                }
                cmd.limit_per_file = atoi(arg);
            }
            i += 2;
            continue;
        }

        if (strcmp(t, "-i") == 0 || strcmp(t, "--include-context") == 0 ||
            strcmp(t, "-x") == 0 || strcmp(t, "--exclude-context") == 0 ||
            strcmp(t, "-f") == 0 || strcmp(t, "--file") == 0) {

            int is_include = (strcmp(t, "-i") == 0 || strcmp(t, "--include-context") == 0);
            int is_exclude = (strcmp(t, "-x") == 0 || strcmp(t, "--exclude-context") == 0);

            i++;
            while (i < tc && !is_flag(tokens[i])) {
                const char *val = tokens[i];
                if (is_include || is_exclude) {
                    if (strcasecmp(val, "noise") == 0) {
                        if (is_include) {
                            if (cmd.include_count + 2 <= MAX_CONTEXT_TYPES) {
                                cmd.includes[cmd.include_count++] = cmd_strdup(&cmd, "COM");
                                cmd.includes[cmd.include_count++] = cmd_strdup(&cmd, "STR");
                            }
                        } else {
                            if (cmd.exclude_count + 2 <= MAX_CONTEXT_TYPES) {
                                cmd.excludes[cmd.exclude_count++] = cmd_strdup(&cmd, "COM");
                                cmd.excludes[cmd.exclude_count++] = cmd_strdup(&cmd, "STR");
                            }
                        }
                    } else {
                        const char *mapped = map_context_web(val);
                        if (!mapped) {
                            /* Mirrors report_invalid_context() in query-index.c;
                             * the pipeline prefixes "Error: " to this message. */
                            char errbuf[320];
                            snprintf(errbuf, sizeof(errbuf),
                                "unrecognized context type '%s' for %s.\n"
                                "Valid types: class iface func arg var exc type prop com str file "
                                "imp exp call ns enum case trait lam label goto macro\n"
                                "Note: Go structs index as 'class', interfaces as 'iface'.",
                                val, is_include ? "-i" : "-x");
                            SET_CMD_ERROR(&cmd, errbuf);
                            goto done;
                        }
                        if (is_include) {
                            if (cmd.include_count < MAX_CONTEXT_TYPES)
                                cmd.includes[cmd.include_count++] = cmd_strdup(&cmd, mapped);
                        } else {
                            if (cmd.exclude_count < MAX_CONTEXT_TYPES)
                                cmd.excludes[cmd.exclude_count++] = cmd_strdup(&cmd, mapped);
                        }
                    }
                } else {
                    if (cmd.file_count < MAX_CONTEXT_TYPES)
                        cmd.files[cmd.file_count++] = cmd_strdup(&cmd, val);
                }
                i++;
            }
            continue;
        }

        /* Column filter flags: -p/--parent, -s/--scope, -ns/--namespace,
         * -m/--modifier, -c/--clue, -t/--type, -d/--definition,
         * --parent-type (virtual) */
        if (strcmp(t, "-p") == 0 || strcmp(t, "--parent") == 0) {
            parse_col_flag_values(&cmd.cf.parent, tokens, tc, &i, &cmd);
            i++; continue;
        }
        if (strcmp(t, "-s") == 0 || strcmp(t, "--scope") == 0) {
            parse_col_flag_values(&cmd.cf.scope, tokens, tc, &i, &cmd);
            i++; continue;
        }
        if (strcmp(t, "-ns") == 0 || strcmp(t, "--namespace") == 0) {
            parse_col_flag_values(&cmd.cf.ns, tokens, tc, &i, &cmd);
            i++; continue;
        }
        if (strcmp(t, "-m") == 0 || strcmp(t, "--modifier") == 0) {
            parse_col_flag_values(&cmd.cf.modifier, tokens, tc, &i, &cmd);
            i++; continue;
        }
        if (strcmp(t, "-c") == 0 || strcmp(t, "--clue") == 0) {
            parse_col_flag_values(&cmd.cf.clue, tokens, tc, &i, &cmd);
            i++; continue;
        }
        if (strcmp(t, "-t") == 0 || strcmp(t, "--type") == 0) {
            parse_col_flag_values(&cmd.cf.type, tokens, tc, &i, &cmd);
            i++; continue;
        }
        if (strcmp(t, "-d") == 0 || strcmp(t, "--definition") == 0) {
            parse_col_flag_values(&cmd.cf.definition, tokens, tc, &i, &cmd);
            i++; continue;
        }
        if (strcmp(t, "--parent-type") == 0) {
            parse_col_flag_values(&cmd.cf.parent_type, tokens, tc, &i, &cmd);
            /* No parent_type column exists; surface the parent column
             * instead, mirroring native's show_columns.parent_symbol = 1 */
            cmd.cf.parent.show = 1;
            i++; continue;
        }

        /* Source-backed flags (-e/-C/-A/-B) and --raw */
        if (strcmp(t, "-e") == 0 || strcmp(t, "--expand") == 0) {
            cmd.expand = 1;
            i++; continue;
        }
        if (strcmp(t, "--raw") == 0) {
            cmd.raw = 1;
            i++; continue;
        }
        if (strcmp(t, "-q") == 0 || strcmp(t, "--quiet") == 0) {
            cmd.quiet = 1;
            i++; continue;
        }
        if (strcmp(t, "-A") == 0 || strcmp(t, "--after-context") == 0) {
            int v = parse_context_value(tokens, tc, &i, &cmd);
            if (cmd.error) goto done;
            cmd.context_after = v;
            i++; continue;
        }
        if (strcmp(t, "-B") == 0 || strcmp(t, "--before-context") == 0) {
            int v = parse_context_value(tokens, tc, &i, &cmd);
            if (cmd.error) goto done;
            cmd.context_before = v;
            i++; continue;
        }
        if (strcmp(t, "-C") == 0 || strcmp(t, "--context") == 0) {
            int v = parse_context_value(tokens, tc, &i, &cmd);
            if (cmd.error) goto done;
            cmd.context_before = cmd.context_after = v;
            i++; continue;
        }

        if (strcmp(t, "--help") == 0 || strcmp(t, "-h") == 0) {
            cmd.help = 1;
            goto done;
        }

        if (strcmp(t, "--list-types") == 0) {
            cmd.list_types = 1;
            goto done;
        }

        if (strcmp(t, "--version") == 0) {
            cmd.version = 1;
            goto done;
        }

        /* Unknown flag — report error instead of silently ignoring */
        {
            char errbuf[256];
            snprintf(errbuf, sizeof(errbuf), "Unknown flag: %s", t);
            errbuf[sizeof(errbuf) - 1] = '\0';
            cmd.error = 1;
            cmd.error_msg = strdup(errbuf);
            cmd.error_msg_malloced = 1;
            if (!cmd.error_msg) {
                cmd.error_msg = strdup("Unknown flag.");
                cmd.error_msg_malloced = 1;
            }
            goto done;
        }
    }

done:
    free_tokens(tokens, tc);

    if (cmd.oom) {
        cmd.error = 1;
        /* Literal string — not strdup'd, must not be freed */
        cmd.error_msg = "out of memory";
        cmd.error_msg_malloced = 0;
    }
    if (!cmd.error && cmd.pattern_count == 0) {
        cmd.error = 1;
        SET_CMD_ERROR(&cmd, "At least one search pattern is required.");
    }
    return cmd;
}

/* Emit the post-"Searching for:" filter header as pre-rendered "HDR|<text>"
 * lines, mirroring the native CLI's header block (query-index.c main()): the
 * include/exclude context types and the extensible column filters.  Composed
 * here (not in the format function) because this is where the parsed structures
 * live; qi_web_format just echoes the HDR lines via print_hdr_lines().
 *
 * The "Filtering by file:" line needs a distinct-file count the JS worker owns,
 * so it is emitted as a one-byte sentinel (HDR|\x01) at the right position
 * (after exclude, before column filters -- matching native order); print_hdr_lines
 * expands it using FILE_FILTER_COUNT from build_info.
 *
 * The "Within symbol(s): ... (N instances)" line is likewise a sentinel
 * (HDR|\x02), emitted last (matching native order); print_hdr_lines expands it
 * using WITHIN_SYMBOLS + WITHIN_COUNT from build_info. */
static void emit_header_lines(WebOutput *wo, const ContextTypeList *include,
                              const ContextTypeList *exclude,
                              const QueryFilters *filters, int definition,
                              int compact, int has_file_filter, int has_within) {
    if (include->count > 0) {
        wo_printf(wo, "\nHDR|Including context types:");
        for (int j = 0; j < include->count; j++)
            wo_printf(wo, " %s", context_to_string(include->types[j], compact));
    }
    if (exclude->count > 0) {
        wo_printf(wo, "\nHDR|Excluding context types:");
        for (int j = 0; j < exclude->count; j++)
            wo_printf(wo, " %s", context_to_string(exclude->types[j], compact));
    }
    /* File-filter sentinel: print_hdr_lines replaces HDR|\x01 with the
     * "Filtering by file: N file(s) matched" line (+ suggestions when 0). */
    if (has_file_filter)
        wo_printf(wo, "\nHDR|\x01");
    /* Extensible column filters, in column_schema.def order -- same X-macro the
     * native CLI uses, so the field name and ordering match exactly. */
#define COLUMN(name, sql_type, c_type, width, full, compact_name, long_flag, short_flag, ...) \
    if (filters->name.count > 0) { \
        wo_printf(wo, "\nHDR|Filtering by " #name ":"); \
        for (int j = 0; j < filters->name.count; j++) \
            wo_printf(wo, " %s", filters->name.values[j]); \
    }
#define INT_COLUMN(name, sql_type, c_type, width, full, compact_name, long_flag, short_flag, ...) \
    if (filters->name.count > 0) { \
        wo_printf(wo, "\nHDR|Filtering by " #name ":"); \
        for (int j = 0; j < filters->name.count; j++) \
            wo_printf(wo, " %s", filters->name.values[j]); \
    }
#include "shared/column_schema.def"
#undef COLUMN
#undef INT_COLUMN
    /* Virtual --parent-type filter has no X-macro entry; emit its line
     * explicitly, matching native's "Filtering by parent type:" wording. */
    if (filters->parent_type.count > 0) {
        wo_printf(wo, "\nHDR|Filtering by parent type:");
        for (int j = 0; j < filters->parent_type.count; j++)
            wo_printf(wo, " %s", filters->parent_type.values[j]);
    }
    /* --def/--usage set cmd.definition (and inject the SQL directly) rather than
     * populating filters.is_definition, so emit its line explicitly when the
     * X-macro above didn't already cover it. */
    if (definition >= 0 && filters->is_definition.count == 0)
        wo_printf(wo, "\nHDR|Filtering by is_definition: %d", definition);
    /* Within sentinel: print_hdr_lines replaces HDR|\x02 with the
     * "Within symbol(s): ... (N instance(s))" line, expanded from
     * WITHIN_SYMBOLS + WITHIN_COUNT.  Emitted last, matching native order. */
    if (has_within)
        wo_printf(wo, "\nHDR|\x02");
}

/* Emit FILE_FILTER_COUNT_SQL: counts distinct (directory, filename) pairs that
 * match the file/context/column filters but NOT the symbol patterns -- mirroring
 * native count_distinct_files (query-index.c).  The "Filtering by file: N" header
 * reports how many files the -f filter spans, independent of the search term. */
static void emit_file_filter_count_sql(WebOutput *wo, ContextTypeList *include,
                                       ContextTypeList *exclude, QueryFilters *filters,
                                       FileFilterList *file_filter, int debug) {
    SqlQueryBuilder b;
    if (init_sql_builder(&b) != 0) return;
    if (sql_append(&b, "SELECT COUNT(*) FROM (SELECT DISTINCT directory, filename "
                       "FROM code_index WHERE 1=1") == 0 &&
        build_common_filters_web(&b, include, exclude, filters, file_filter, NULL, debug, "") == 0 &&
        sql_append(&b, ")") == 0) {
        wo_printf(wo, "\nFILE_FILTER_COUNT_SQL|%s", b.sql);
    }
    free_sql_builder(&b);
}

/* Emit one filter-exclusion diagnostic count query (NRD_SQL_<flag_suffix>):
 * the main query's match count with one filter cleared by the caller, so the
 * no-results formatter can name the culprit flag (diagnose_filter_exclusion in
 * query-index.c).  `definition` re-applies the --def/--usage injection (-1 for
 * none, or when the probe is clearing -d itself). */
static void emit_nrd_count_sql(WebOutput *wo, const char *flag_suffix,
                               PatternList *patterns,
                               ContextTypeList *include, ContextTypeList *exclude,
                               QueryFilters *filters, FileFilterList *file_filter,
                               int line_range, int definition, int debug) {
    SqlQueryBuilder b;
    if (init_sql_builder(&b) != 0) return;
    if (sql_append(&b, "SELECT COUNT(*) FROM code_index WHERE (") == 0 &&
        build_query_filters_web(&b, patterns, include, exclude, filters,
                                file_filter, NULL, line_range, debug) == 0 &&
        (definition < 0 ||
         sql_append(&b, " AND is_definition = %d", definition) == 0)) {
        wo_printf(wo, "\nNRD_SQL_%s|%s", flag_suffix, b.sql);
    }
    free_sql_builder(&b);
}

static int file_pattern_raw_is_plain_name(const char *raw) {
    return raw && raw[0] && !strchr(raw, '/') && !strchr(raw, '.') &&
           !strchr(raw, '%') && !strchr(raw, '*') && !strchr(raw, '_') &&
           !strchr(raw, '\\');
}

/* Emit per-pattern probes for the unmatched -f warning (warning when a filter
 * matches no indexed file). The worker runs each *_SQL probe and appends the
 * 0/1 result as FILE_FILTER_CHECK_<i> / FILE_FILTER_DIR_<i>; the formatter then
 * prints the warning and optional directory hint. */
static void emit_file_pattern_probes(WebOutput *wo, const FileFilterList *file_filter) {
    if (!file_filter || file_filter->count == 0) return;

    wo_printf(wo, "\nFILE_FILTER_PATTERN_COUNT|%d", file_filter->count);
    for (int i = 0; i < file_filter->count; i++) {
        const FilePattern *pattern = &file_filter->patterns[i];
        const char *raw = pattern->raw ? pattern->raw : pattern->filename;
        wo_printf(wo, "\nFILE_FILTER_PATTERN_%d|%s", i, raw);

        SqlQueryBuilder b;
        if (init_sql_builder(&b) != 0) continue;
        FileFilterList one = {0};
        one.count = 1;
        one.patterns[0].directory = pattern->directory;
        one.patterns[0].filename = pattern->filename;
        if (sql_append(&b, "SELECT EXISTS(SELECT 1 FROM code_index WHERE ") == 0 &&
            append_file_filter_condition_web(&b, &one, "") == 0 &&
            sql_append(&b, ")") == 0) {
            wo_printf(wo, "\nFILE_FILTER_CHECK_SQL_%d|%s", i, b.sql);
        }
        free_sql_builder(&b);

        if (!file_pattern_raw_is_plain_name(raw)) continue;
        SqlQueryBuilder d;
        if (init_sql_builder(&d) != 0) continue;
        char *like = sqlite3_mprintf("%%/%s/%%", raw);
        char *escaped = like ? sqlite3_mprintf("%q", like) : NULL;
        if (escaped &&
            sql_append(&d,
                "SELECT EXISTS(SELECT 1 FROM code_index WHERE directory LIKE %s ESCAPE '\\')",
                escaped) == 0) {
            wo_printf(wo, "\nFILE_FILTER_DIR_SQL_%d|%s", i, d.sql);
        }
        sqlite3_free(like);
        sqlite3_free(escaped);
        free_sql_builder(&d);
    }
}

/* Emit the unfiltered-match count and directory-grouped excluded-match query
 * for the success-path -f footer. The worker appends FILE_FILTER_UNFILTERED_TOTAL
 * and FILE_FILTER_EXCLUDED_DIRS (tab-separated directory/count pairs); the
 * formatter renders the capped footer. */
static void emit_file_filter_excluded_probes(WebOutput *wo, PatternList *patterns,
                                             ContextTypeList *include, ContextTypeList *exclude,
                                             QueryFilters *filters, FileFilterList *file_filter,
                                             int definition, int debug) {
    FileFilterList no_files = {0};

    SqlQueryBuilder b;
    if (init_sql_builder(&b) == 0) {
        if (sql_append(&b, "SELECT COUNT(*) FROM code_index WHERE (") == 0 &&
            build_query_filters_web(&b, patterns, include, exclude, filters,
                                    &no_files, NULL, -1, debug) == 0 &&
            (definition < 0 ||
             sql_append(&b, " AND is_definition = %d", definition) == 0)) {
            wo_printf(wo, "\nFILE_FILTER_UNFILTERED_SQL|%s", b.sql);
        }
        free_sql_builder(&b);
    }

    SqlQueryBuilder d;
    if (init_sql_builder(&d) == 0) {
        if (sql_append(&d, "SELECT directory, COUNT(*) FROM code_index WHERE (") == 0 &&
            build_query_filters_web(&d, patterns, include, exclude, filters,
                                    &no_files, NULL, -1, debug) == 0 &&
            sql_append(&d, " AND NOT ") == 0 &&
            append_file_filter_condition_web(&d, file_filter, "") == 0 &&
            (definition < 0 ||
             sql_append(&d, " AND is_definition = %d", definition) == 0) &&
            sql_append(&d, " GROUP BY directory ORDER BY COUNT(*) DESC, directory LIMIT 3") == 0) {
            wo_printf(wo, "\nFILE_FILTER_EXCLUDED_DIRS_SQL|%s", d.sql);
        }
        free_sql_builder(&d);
    }
}

/* Help text for the browser terminal -- mirrors native show_help_compact()
 * (query-index.c) but uses wo_printf.  Database flags (--db-file) and the
 * config-file note are omitted; they are irrelevant in the WASM context. */
static void show_help_compact_web(WebOutput *wo) {
    wo_printf(wo, "Usage: qi PATTERN [PATTERN...] [OPTIONS]\n");
    wo_printf(wo, "Search indexed code symbols.\n");
    wo_printf(wo, "Example: qi getUserById --def -e\n");
    wo_printf(wo, "Note: qi searches identifiers and indexed symbol metadata, not arbitrary text.\n");
    wo_printf(wo, "\n");

    wo_printf(wo, "Quick Start:\n");
    wo_printf(wo, "  qi user                       find symbol (exact match)\n");
    wo_printf(wo, "  qi user%% -i func var          only functions/variables (starts with user)\n");
    wo_printf(wo, "  qi '*user*' -x noise -C 3     skip comments/strings, show 3 lines of context (contains user)\n");
    wo_printf(wo, "  qi getUserById --def -e       show full definition (LLMs: add --raw flag for Edit anchors)\n");
    wo_printf(wo, "  qi %% -f query-index.c --toc   show file structure\n");
    wo_printf(wo, "\n");

    wo_printf(wo, "Match:\n");
    wo_printf(wo, "  -i, --include-context TYPE...  only these contexts\n");
    wo_printf(wo, "  -x, --exclude-context TYPE...  exclude these contexts\n");
    wo_printf(wo, "  -x noise                       exclude comments and strings\n");
    wo_printf(wo, "      --and [RANGE]              require all patterns on same/nearby lines\n");
    wo_printf(wo, "\n");

    wo_printf(wo, "Filter:\n");
    wo_printf(wo, "  -f, --file PATTERN...          filter files: database.c, .py, shared/, shared/*.c\n");
#define COLUMN(name, sql_type, c_type, width, full, compact_name, long_flag, short_flag, max_len, help_desc, help_example) \
    { \
        char flag_text[64]; \
        snprintf(flag_text, sizeof(flag_text), "-%s, --%s PATTERN", #short_flag, #long_flag); \
        wo_printf(wo, "  %-30s %s\n", flag_text, help_desc); \
    }
#define INT_COLUMN(name, sql_type, c_type, width, full, compact_name, long_flag, short_flag, help_desc, help_example) \
    { \
        char flag_text[64]; \
        snprintf(flag_text, sizeof(flag_text), "-%s, --%s [0|1]", #short_flag, #long_flag); \
        wo_printf(wo, "  %-30s %s\n", flag_text, help_desc); \
    }
#include "shared/column_schema.def"
#undef COLUMN
#undef INT_COLUMN
    wo_printf(wo, "      --parent-type PATTERN...   filter by parent's declared type (resolves parent to its definition)\n");
    wo_printf(wo, "      --def                      definitions only\n");
    wo_printf(wo, "      --usage                    usages only\n");
    wo_printf(wo, "      --lines LINE|START-END     filter line/range\n");
    wo_printf(wo, "  -w, --within SYMBOL...         search inside definitions\n");
    wo_printf(wo, "  -l, --limit NUM                limit matches\n");
    wo_printf(wo, "  -lpf, --limit-per-file NUM     limit matches per file\n");
    wo_printf(wo, "\n");

    wo_printf(wo, "Display:\n");
    wo_printf(wo, "  -e, --expand                   show full definitions\n");
    wo_printf(wo, "  -C, --context NUM              lines before and after\n");
    wo_printf(wo, "  -A, --after-context NUM        lines after\n");
    wo_printf(wo, "  -B, --before-context NUM       lines before\n");
    wo_printf(wo, "      --files                    list matching files only\n");
    wo_printf(wo, "      --toc                      file table of contents; use with -f\n");
    wo_printf(wo, "      --columns COL...           choose columns (supports aliases): line sym ctx");
#define COLUMN(name, sql_type, c_type, width, full, compact_name, long_flag, short_flag, ...) \
    { \
        char lower[32]; \
        to_lowercase_copy(#compact_name, lower, sizeof(lower)); \
        wo_printf(wo, " %s", lower); \
    }
#define INT_COLUMN(name, sql_type, c_type, width, full, compact_name, long_flag, short_flag, ...) \
    { \
        char lower[32]; \
        to_lowercase_copy(#compact_name, lower, sizeof(lower)); \
        wo_printf(wo, " %s", lower); \
    }
#include "shared/column_schema.def"
#undef COLUMN
#undef INT_COLUMN
    wo_printf(wo, "\n");
    wo_printf(wo, "  -v, --verbose                  all columns\n");
    wo_printf(wo, "      --full                     full column names\n");
    wo_printf(wo, "      --raw                      source only; useful with -e/-A/-B\n");
    wo_printf(wo, "  -q, --quiet                    drop banner/footer/rule chrome; keep header + rows\n");
    wo_printf(wo, "\n");

    wo_printf(wo, "      --debug                    show SQL\n");
    wo_printf(wo, "\n");

    wo_printf(wo, "Types: func call class var arg type prop com str; use --list-types for all.\n");
    wo_printf(wo, "Patterns: case-insensitive, exact by default; wildcards: %% or * any chars, _ or . one char (* needs shell quoting).\n");
    wo_printf(wo, "Filters: case-insensitive, fuzzy by default.\n");
    wo_printf(wo, "\n");

    wo_printf(wo, "Configuration:\n");
    wo_printf(wo, "  Config file: ./.smconfig or ~/.smconfig. CLI flags override config\n");
    wo_printf(wo, "  Format: [qi] section header, then one flag per line. Example: --db-file /dev/shm/index.db\n");
    wo_printf(wo, "\n");
    wo_printf(wo, "Please email bug reports to bugs@sourceminder.org.\n");
}

EMSCRIPTEN_KEEPALIVE
char *qi_web_help(void) {
    WebOutput wo;
    if (wo_init(&wo) != 0) return strdup("Error: out of memory.");
    show_help_compact_web(&wo);
    { char *r = wo_steal(&wo); return r ? r : strdup("Error: out of memory."); }
}

/* Context-type table for --list-types -- verbatim twin of native
 * print_context_types() (query-index.c).  The native table is hardcoded (not
 * generated from column_schema.def), so keep this in sync by hand if the CLI
 * list changes. */
EMSCRIPTEN_KEEPALIVE
char *qi_web_list_types(void) {
    WebOutput wo;
    if (wo_init(&wo) != 0) return strdup("Error: out of memory.");
    wo_printf(&wo, "Context Types (use full or abbreviated forms, case insensitive):\n");
    wo_printf(&wo, "  %-12s %-9s %s\n", "Full Name", "Short", "Description");
    wo_printf(&wo, "  %-12s %-9s %s\n", "------------", "-----", "-----------");
    wo_printf(&wo, "  %-12s %-9s %s\n", "argument", "arg", "Function parameters");
    wo_printf(&wo, "  %-12s %-9s %s\n", "call", "-", "Function/method calls");
    wo_printf(&wo, "  %-12s %-9s %s\n", "case", "-", "Enum values/cases");
    wo_printf(&wo, "  %-12s %-9s %s\n", "class", "-", "Class definitions");
    wo_printf(&wo, "  %-12s %-9s %s\n", "comment", "com", "Words from comments");
    wo_printf(&wo, "  %-12s %-9s %s\n", "enum", "-", "Enum type definitions");
    wo_printf(&wo, "  %-12s %-9s %s\n", "exception", "exc", "Exception classes");
    wo_printf(&wo, "  %-12s %-9s %s\n", "export", "exp", "Export statements");
    wo_printf(&wo, "  %-12s %-9s %s\n", "filename", "file", "Filename without extension");
    wo_printf(&wo, "  %-12s %-9s %s\n", "function", "func", "Function/method definitions");
    wo_printf(&wo, "  %-12s %-9s %s\n", "goto", "-", "Goto statements (C)");
    wo_printf(&wo, "  %-12s %-9s %s\n", "import", "imp", "Import/include statements");
    wo_printf(&wo, "  %-12s %-9s %s\n", "interface", "iface", "Interface definitions");
    wo_printf(&wo, "  %-12s %-9s %s\n", "label", "-", "Labels (for goto in C)");
    wo_printf(&wo, "  %-12s %-9s %s\n", "lambda", "lam", "Lambda/arrow functions");
    wo_printf(&wo, "  %-12s %-9s %s\n", "macro", "-", "Preprocessor macros");
    wo_printf(&wo, "  %-12s %-9s %s\n", "namespace", "ns", "Namespace/package declarations");
    wo_printf(&wo, "  %-12s %-9s %s\n", "property", "prop", "Class/struct fields");
    wo_printf(&wo, "  %-12s %-9s %s\n", "string", "str", "Words from string literals");
    wo_printf(&wo, "  %-12s %-9s %s\n", "trait", "-", "Trait definitions (PHP)");
    wo_printf(&wo, "  %-12s %-9s %s\n", "type", "-", "Type definitions (struct, enum, etc.)");
    wo_printf(&wo, "  %-12s %-9s %s\n", "variable", "var", "Variables and constants");
    wo_printf(&wo, "\n");
    wo_printf(&wo, "  Examples: -i func, -i function, -i FUNC all work the same\n");
    wo_printf(&wo, "  Special: -x noise expands to -x comment string\n");
    { char *r = wo_steal(&wo); return r ? r : strdup("Error: out of memory."); }
}

/* Version info for --version.  VERSION is the shared build version (constants.h);
 * the "(WASM)" suffix marks this as the WebAssembly port.  The SQLite version is
 * appended by the JS pipeline from the live sqlite-wasm connection
 * (SELECT sqlite_version()) since sqlite3 is not linked into this module.  No
 * tree-sitter line: the port queries pre-indexed DBs and never parses source. */
EMSCRIPTEN_KEEPALIVE
char *qi_web_version(void) {
    WebOutput wo;
    if (wo_init(&wo) != 0) return strdup("Error: out of memory.");
    wo_printf(&wo, "%s (WASM)\n", VERSION);
    { char *r = wo_steal(&wo); return r ? r : strdup("Error: out of memory."); }
}

/* =================================================================
 * Exported API 1: build SQL from command text
 * Returns: "PATTERNS|p1 p2\nSQL|...\nLIMIT|20\nERROR|OK"
 *   or:   "ERROR|message"
 * ================================================================= */

EMSCRIPTEN_KEEPALIVE
char *qi_web_build(const char *command) {
    WebOutput wo;
    if (wo_init(&wo) != 0) return strdup("ERROR|out of memory");

    if (!command || !command[0]) {
        wo_free(&wo);
        return strdup("ERROR|Empty command.");
    }

    WebCommand cmd = parse_command(command);

    /* In TOC mode patterns are optional symbol filters -- override the
     * "no patterns" error from parse_command. */
    if (cmd.toc_mode && cmd.error && cmd.error_msg &&
        strcmp(cmd.error_msg, "At least one search pattern is required.") == 0) {
        if (cmd.error_msg_malloced) { free(cmd.error_msg); cmd.error_msg_malloced = 0; }
        cmd.error_msg = NULL;
        cmd.error = 0;
    }

    /* Help mode needs no patterns -- override the same error. */
    if (cmd.help && cmd.error && cmd.error_msg &&
        strcmp(cmd.error_msg, "At least one search pattern is required.") == 0) {
        if (cmd.error_msg_malloced) { free(cmd.error_msg); cmd.error_msg_malloced = 0; }
        cmd.error_msg = NULL;
        cmd.error = 0;
    }

    /* --list-types needs no patterns -- override the same error. */
    if (cmd.list_types && cmd.error && cmd.error_msg &&
        strcmp(cmd.error_msg, "At least one search pattern is required.") == 0) {
        if (cmd.error_msg_malloced) { free(cmd.error_msg); cmd.error_msg_malloced = 0; }
        cmd.error_msg = NULL;
        cmd.error = 0;
    }

    /* --version needs no patterns -- override the same error. */
    if (cmd.version && cmd.error && cmd.error_msg &&
        strcmp(cmd.error_msg, "At least one search pattern is required.") == 0) {
        if (cmd.error_msg_malloced) { free(cmd.error_msg); cmd.error_msg_malloced = 0; }
        cmd.error_msg = NULL;
        cmd.error = 0;
    }

    if (cmd.error) {
        wo_printf(&wo, "ERROR|%s", cmd.error_msg);
        free_command(&cmd);
        { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
    }

    /* Cross-mode metadata, emitted first so every mode's build_info carries it
     * (build_info lines are order-independent: JS and find_build_line key by
     * name).  ALT_WARN*: the grep-style alternation teaching warning -- native
     * prints it to stderr at parse time, so it shows in every mode and
     * survives -q; the formatters print these lines ahead of their output. */
    if (cmd.quiet)
        wo_printf(&wo, "QUIET|1\n");
    if (cmd.alt_original) {
        wo_printf(&wo, "ALT_WARN1|qi: '%s' contains grep-style %s alternation; searching for %s instead.\n",
                  cmd.alt_original, cmd.alt_sep, cmd.alt_alternatives);
        wo_printf(&wo, "ALT_WARN2|    Pass symbols as separate arguments: qi %s\n",
                  cmd.alt_alternatives);
        if (cmd.line_range >= 0)
            wo_printf(&wo, "ALT_WARN3|    --and [N] is used to find matches within a certain number of lines from eachother (0 by default).\n");
    }

    /* Help mode: signal the pipeline to call qi_web_help() -- no DB needed. */
    if (cmd.help) {
        wo_printf(&wo, "MODE|help\nERROR|OK");
        free_command(&cmd);
        { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
    }

    /* --list-types: signal the pipeline to call qi_web_list_types() -- no DB. */
    if (cmd.list_types) {
        wo_printf(&wo, "MODE|list-types\nERROR|OK");
        free_command(&cmd);
        { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
    }

    /* --version: signal the pipeline to call qi_web_version() and append the
     * live SQLite version -- no DB rows needed. */
    if (cmd.version) {
        wo_printf(&wo, "MODE|version\nERROR|OK");
        free_command(&cmd);
        { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
    }

    /* -- TOC mode: build TOC SQL and return early -- */
    if (cmd.toc_mode) {
        if (cmd.file_count == 0) {
            wo_printf(&wo, "ERROR|--toc requires -f <file_pattern>");
            free_command(&cmd);
            { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
        }

        /* Build file patterns (normalized LIKE patterns) */
        TocWebFilePattern *toc_fps = malloc(sizeof(TocWebFilePattern) * (size_t)cmd.file_count);
        if (!toc_fps) {
            wo_printf(&wo, "ERROR|out of memory");
            free_command(&cmd);
            { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
        }
        int toc_fp_count = 0;
        for (int i = 0; i < cmd.file_count; i++) {
            char *dir = NULL, *file = NULL;
            if (process_file_pattern_web(cmd.files[i], &dir, &file) == 0 && file) {
                toc_fps[toc_fp_count].directory = dir;
                toc_fps[toc_fp_count].filename = file;
                toc_fp_count++;
            }
        }

        /* Build symbol patterns (wildcard-converted) */
        const char **sym_pats = NULL;
        int sym_pat_count = 0;
        int sym_pat_error = 0;
        /* A bare "%" is swallowed silently: `qi % -f x --toc` behaves exactly
         * like `qi -f x --toc` (no symbol filter), matching native query-index.c
         * which skips symbol_patterns when patterns[0] == "%". */
        if (cmd.pattern_count > 0 && strcmp(cmd.patterns[0], "%") != 0) {
            sym_pats = malloc(sizeof(const char *) * (size_t)cmd.pattern_count);
            if (!sym_pats) {
                sym_pat_error = 1;
            } else {
                for (int i = 0; i < cmd.pattern_count; i++) {
                    char *conv = malloc(SYMBOL_MAX_LENGTH);
                    if (!conv) {
                        sym_pat_error = 1;
                        break;
                    }
                    convert_wildcards_web(cmd.patterns[i], conv, SYMBOL_MAX_LENGTH);
                    sym_pats[i] = conv;
                    sym_pat_count++;
                }
            }
            if (sym_pat_error) {
                for (int i = 0; i < sym_pat_count; i++)
                    free((void *)sym_pats[i]);
                free(sym_pats);
                sym_pats = NULL;
                sym_pat_count = 0;
            }
        }
        if (sym_pat_error) {
            for (int i = 0; i < toc_fp_count; i++) {
                free((void *)toc_fps[i].directory);
                free((void *)toc_fps[i].filename);
            }
            free(toc_fps);
            wo_printf(&wo, "ERROR|out of memory");
            free_command(&cmd);
            { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
        }

        TocWebConfig config = {
            .file_patterns       = toc_fps,
            .file_pattern_count  = toc_fp_count,
            .symbol_patterns     = (const char **)sym_pats,
            .symbol_pattern_count = sym_pat_count,
            .include_contexts    = (const char **)cmd.includes,
            .include_context_count = cmd.include_count,
            .exclude_contexts    = (const char **)cmd.excludes,
            .exclude_context_count = cmd.exclude_count,
            .limit               = cmd.limit,
        };

        char *toc_sql = build_toc_web_sql(&config);

        /* Emit build_info */
        wo_printf(&wo, "MODE|toc\n");
        wo_printf(&wo, "PATTERNS|");
        for (int i = 0; i < cmd.pattern_count; i++) {
            if (i > 0) wo_printf(&wo, " ");
            wo_printf(&wo, "%s", cmd.patterns[i]);
        }
        if (toc_sql) {
            wo_printf(&wo, "\nTOC_SQL|%s", toc_sql);
            /* COUNT breakdown SQL */
            wo_printf(&wo, "\nTOC_COUNT_SQL|SELECT context, "
                             "CASE WHEN context = 'IMP' THEN COUNT(DISTINCT full_symbol) "
                             "ELSE COUNT(*) END "
                             "FROM (%s) GROUP BY context", toc_sql);
            free(toc_sql);
        } else {
            wo_printf(&wo, "\nTOC_SQL|");
            wo_printf(&wo, "\nTOC_COUNT_SQL|");
        }
        wo_printf(&wo, "\nLIMIT|%d", cmd.limit);
        if (cmd.include_count > 0) {
            wo_printf(&wo, "\nTOC_INCLUDES|");
            for (int i = 0; i < cmd.include_count; i++) {
                if (i > 0) wo_printf(&wo, " ");
                wo_printf(&wo, "%s", cmd.includes[i]);
            }
        }
        if (cmd.debug) wo_printf(&wo, "\nDEBUG|1");
        wo_printf(&wo, "\nERROR|OK");

        /* Cleanup */
        for (int i = 0; i < toc_fp_count; i++) {
            free((void *)toc_fps[i].directory);
            free((void *)toc_fps[i].filename);
        }
        free(toc_fps);
        if (sym_pats) {
            for (int i = 0; i < sym_pat_count; i++) free((void *)sym_pats[i]);
            free(sym_pats);
        }
        free_command(&cmd);
        { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
    }

    /* Build PatternList (with wildcard conversion) */
    PatternList patterns;
    patterns.count = cmd.pattern_count;
    for (int i = 0; i < cmd.pattern_count; i++) {
        char converted[SYMBOL_MAX_LENGTH];
        convert_wildcards_web(cmd.patterns[i], converted, sizeof(converted));
        patterns.patterns[i] = strdup(converted);
    }

    /* Build ContextTypeLists */
    ContextTypeList include = {0};
    ContextTypeList exclude = {0};
    for (int i = 0; i < cmd.include_count; i++) {
        char upper[CONTEXT_TYPE_MAX_LENGTH];
        snprintf(upper, sizeof(upper), "%s", cmd.includes[i]);
        to_upper(upper);
        include.types[i] = string_to_context(upper);
        include.count++;
    }
    for (int i = 0; i < cmd.exclude_count; i++) {
        char upper[CONTEXT_TYPE_MAX_LENGTH];
        snprintf(upper, sizeof(upper), "%s", cmd.excludes[i]);
        to_upper(upper);
        exclude.types[i] = string_to_context(upper);
        exclude.count++;
    }

    /* Precedence: -i (include) overrides -x (exclude), matching the native CLI
     * (query-index.c) -- so a config-file `-x noise` default yields to an
     * explicit -i.  Clears it for both the SQL and the header. */
    if (include.count > 0 && exclude.count > 0)
        exclude.count = 0;

    /* Build FileFilterList */
    FileFilterList file_filter = {0};
    for (int i = 0; i < cmd.file_count && i < MAX_CONTEXT_TYPES; i++) {
        char *dir = NULL, *file = NULL;
        if (process_file_pattern_web(cmd.files[i], &dir, &file) == 0 && file) {
            char *raw = cmd_strdup(&cmd, cmd.files[i]);
            if (!raw) {
                free(dir);
                free(file);
                wo_printf(&wo, "ERROR|out of memory");
                goto cleanup;
            }
            file_filter.patterns[file_filter.count].directory = dir;
            file_filter.patterns[file_filter.count].filename = file;
            file_filter.patterns[file_filter.count].raw = raw;
            file_filter.count++;
        }
    }

    /* Build QueryFilters */
    QueryFilters filters;
    memset(&filters, 0, sizeof(filters));
    filters.line_start = -1;
    filters.line_end = -1;

    /* Populate extensible column filters from parsed flags */
#define POPULATE_COL_FILTER(field, src) do { \
    for (int _j = 0; _j < (src).count; _j++) { \
        if ((field).count < MAX_CONTEXT_TYPES) { \
            char _conv[SYMBOL_MAX_LENGTH]; \
            convert_wildcards_web((src).values[_j], _conv, sizeof(_conv)); \
            (field).values[(field).count++] = strdup(_conv); \
        } \
    } \
} while(0)
    POPULATE_COL_FILTER(filters.parent_symbol, cmd.cf.parent);
    POPULATE_COL_FILTER(filters.scope, cmd.cf.scope);
    POPULATE_COL_FILTER(filters.namespace, cmd.cf.ns);
    POPULATE_COL_FILTER(filters.modifier, cmd.cf.modifier);
    POPULATE_COL_FILTER(filters.clue, cmd.cf.clue);
    POPULATE_COL_FILTER(filters.type, cmd.cf.type);
    POPULATE_COL_FILTER(filters.is_definition, cmd.cf.definition);
    POPULATE_COL_FILTER(filters.parent_type, cmd.cf.parent_type);
#undef POPULATE_COL_FILTER

    /* -- Files mode: SELECT DISTINCT directory, filename with same WHERE clause -- */
    if (cmd.files_mode) {
        SqlQueryBuilder builder;
        if (init_sql_builder(&builder) != 0) {
            wo_printf(&wo, "ERROR|SQL builder init failed");
            goto cleanup;
        }
        if (sql_append(&builder, "SELECT DISTINCT directory, filename FROM code_index WHERE (") != 0 ||
            build_query_filters_web(&builder, &patterns, &include, &exclude,
                                    &filters, &file_filter, NULL, cmd.line_range, cmd.debug) != 0 ||
            sql_append(&builder, " ORDER BY directory, filename") != 0) {
            wo_printf(&wo, "ERROR|SQL build failed");
            free_sql_builder(&builder);
            goto cleanup;
        }
        wo_printf(&wo, "MODE|files\nPATTERNS|");
        for (int i = 0; i < cmd.pattern_count; i++) {
            if (i > 0) wo_printf(&wo, " ");
            wo_printf(&wo, "%s", cmd.patterns[i]);
        }
        wo_printf(&wo, "\nFILES_SQL|%s", builder.sql);
        if (file_filter.count > 0)
            emit_file_filter_count_sql(&wo, &include, &exclude, &filters, &file_filter, cmd.debug);
        emit_header_lines(&wo, &include, &exclude, &filters, cmd.definition, cmd.compact, file_filter.count > 0, cmd.within_count > 0);
        emit_file_pattern_probes(&wo, &file_filter);
        wo_printf(&wo, "\nLIMIT|%d\nERROR|OK", cmd.limit);
        free_sql_builder(&builder);
        goto cleanup;
    }

    /* Build SQL */
    SqlQueryBuilder builder;
    if (init_sql_builder(&builder) != 0) {
        wo_printf(&wo, "ERROR|SQL builder init failed");
        goto cleanup;
    }

    if (build_query_sql_web(&builder, &patterns, &include, &exclude,
                            &filters, &file_filter, NULL, cmd.line_range, cmd.debug) != 0) {
        wo_printf(&wo, "ERROR|SQL build failed");
        free_sql_builder(&builder);
        goto cleanup;
    }

    /* Inject --def/--usage filter */
    if (cmd.definition >= 0) {
        char *order_pos = strstr(builder.sql, "ORDER BY");
        if (order_pos) {
            char *saved = strdup(order_pos);
            if (!saved) {
                wo_printf(&wo, "ERROR|out of memory");
                goto cleanup;
            }
            *order_pos = '\0';
            builder.offset = (int)(order_pos - builder.sql);
            sql_append(&builder, " AND is_definition = %d ", cmd.definition);
            sql_append(&builder, "%s", saved);
            free(saved);
        }
    }

    /* Build output: PATTERNS line, COUNT_SQL line, SQL line, LIMIT line, metadata, ERROR line */
    wo_printf(&wo, "PATTERNS|");
    for (int i = 0; i < cmd.pattern_count; i++) {
        if (i > 0) wo_printf(&wo, " ");
        wo_printf(&wo, "%s", cmd.patterns[i]);
    }

    /* Derive COUNT_SQL and BREAKDOWN_SQL from main SQL: strip ORDER BY, swap SELECT */
    {
        const char *select_star = "SELECT * ";
        const char *star = strstr(builder.sql, select_star);
        const char *order = star ? strstr(builder.sql, "ORDER BY") : NULL;
        if (star && order && order > star) {
            size_t after_star = (size_t)((star - builder.sql) + strlen(select_star));
            size_t where_len = (size_t)(order - (builder.sql + after_star));
            wo_printf(&wo, "\nCOUNT_SQL|SELECT COUNT(*) %.*s",
                (int)where_len, builder.sql + after_star);
            /* Proximity queries alias the table as "ci"; use qualified column name */
            int has_alias = (strstr(builder.sql, "code_index ci") != NULL);
            const char *ctx = has_alias ? "ci.context" : "context";
            wo_printf(&wo, "\nBREAKDOWN_SQL|SELECT %s, COUNT(*) as cnt %.*s"
                           "GROUP BY %s ORDER BY cnt DESC",
                ctx, (int)where_len, builder.sql + after_star, ctx);
        }
    }

    wo_printf(&wo, "\nSQL|%s\nLIMIT|%d", builder.sql, cmd.limit);
    if (cmd.limit_per_file > 0)
        wo_printf(&wo, "\nLIMIT_PER_FILE|%d", cmd.limit_per_file);
    if (file_filter.count > 0)
        emit_file_filter_count_sql(&wo, &include, &exclude, &filters, &file_filter, cmd.debug);
    emit_header_lines(&wo, &include, &exclude, &filters, cmd.definition, cmd.compact, file_filter.count > 0, cmd.within_count > 0);

    /* No-results diagnostics (consumed by the pipeline only when the main query
     * returns zero rows -> qi_web_format_no_results).  Mirrors query-index.c:
     *  - NR_PATTERNS: the wildcard-converted patterns, for the message wording
     *    and the '%'-gate that decides partial-match retry (same as native).
     *  - NR_EXACT_i / NR_WILD_i: filter-free match counts (count_pattern_matches)
     *    for the exact pattern and its '%pattern%' partial form.
     *  - NR_RETRY_SQL: the full query re-built with the single pattern wildcarded
     *    (the `goto retry_query` path); only for one plain (no-'%') pattern. */
    {
        int has_filters = (include.count > 0 || exclude.count > 0 ||
                           file_filter.count > 0 || cmd.definition >= 0);
#define COLUMN(name, ...) if (filters.name.count > 0) has_filters = 1;
#define INT_COLUMN(name, ...) if (filters.name.count > 0) has_filters = 1;
#include "shared/column_schema.def"
#undef COLUMN
#undef INT_COLUMN
        if (filters.parent_type.count > 0) has_filters = 1;
        if (has_filters) wo_printf(&wo, "\nHAS_FILTERS|1");

        wo_printf(&wo, "\nNR_PATTERNS|");
        for (int i = 0; i < patterns.count; i++) {
            if (i > 0) wo_printf(&wo, " ");
            wo_printf(&wo, "%s", patterns.patterns[i]);
        }

        for (int i = 0; i < patterns.count; i++) {
            /* `symbol`, not `full_symbol`: this must count what the main query
             * matches, or the diagnostics claim matches the suggested command
             * cannot return. Mirrors native count_pattern_matches. */
            char *eq = sqlite3_mprintf(
                "SELECT COUNT(*) FROM code_index WHERE symbol LIKE %q ESCAPE '\\'",
                patterns.patterns[i]);
            if (eq) { wo_printf(&wo, "\nNR_EXACT_%d|%s", i, eq); sqlite3_free(eq); }
            /* Partial-match count only when the converted pattern has no '%'
             * wildcard (native gates on strchr(pattern, '%') == NULL). */
            if (strchr(patterns.patterns[i], '%') == NULL) {
                char *wild = sqlite3_mprintf("%%%s%%", patterns.patterns[i]);
                if (wild) {
                    char *wq = sqlite3_mprintf(
                        "SELECT COUNT(*) FROM code_index WHERE symbol LIKE %q ESCAPE '\\'",
                        wild);
                    if (wq) { wo_printf(&wo, "\nNR_WILD_%d|%s", i, wq); sqlite3_free(wq); }
                    sqlite3_free(wild);
                }
            }
        }

        if (patterns.count == 1 && strchr(patterns.patterns[0], '%') == NULL) {
            char *wild = sqlite3_mprintf("%%%s%%", patterns.patterns[0]);
            if (wild) {
                PatternList wpl;
                wpl.count = 1;
                wpl.patterns[0] = wild;
                SqlQueryBuilder rb;
                if (init_sql_builder(&rb) == 0) {
                    if (build_query_sql_web(&rb, &wpl, &include, &exclude,
                                            &filters, &file_filter, NULL,
                                            cmd.line_range, cmd.debug) == 0) {
                        /* Mirror the main SQL's --def/--usage injection. */
                        if (cmd.definition >= 0) {
                            char *order_pos = strstr(rb.sql, "ORDER BY");
                            if (order_pos) {
                                char *saved = strdup(order_pos);
                                if (saved) {
                                    *order_pos = '\0';
                                    rb.offset = (int)(order_pos - rb.sql);
                                    sql_append(&rb, " AND is_definition = %d ", cmd.definition);
                                    sql_append(&rb, "%s", saved);
                                    free(saved);
                                }
                            }
                        }
                        wo_printf(&wo, "\nNR_RETRY_SQL|%s", rb.sql);
                    }
                    free_sql_builder(&rb);
                }
                sqlite3_free(wild);
            }
        }

        /* Filter-exclusion diagnostics: one count probe per narrowing filter,
         * each with exactly that filter cleared, so qi_web_format_no_results
         * can name the culprit flag (diagnose_filter_exclusion in
         * query-index.c).  The pipeline runs each NRD_SQL_<flag> only on a
         * zero-result query and hands the counts back as NRD_CNT_<flag>.
         * Skipped when --within is active (it redefines what a match is;
         * native falls back to the generic message) and for --and queries
         * (native reports "No lines contain ALL patterns together." first). */
        if (has_filters && cmd.within_count == 0 && cmd.line_range < 0) {
            ContextTypeList no_ctx = {0};
            FileFilterList no_files = {0};
            if (include.count > 0)
                emit_nrd_count_sql(&wo, "i", &patterns, &no_ctx, &exclude, &filters,
                                   &file_filter, cmd.line_range, cmd.definition, cmd.debug);
            if (file_filter.count > 0) {
                emit_nrd_count_sql(&wo, "f", &patterns, &include, &exclude, &filters,
                                   &no_files, cmd.line_range, cmd.definition, cmd.debug);
                /* File hint: where the matches actually live, ignoring -f
                 * (print_file_filter_hint + get_total_file_count in native). */
                SqlQueryBuilder hb;
                if (init_sql_builder(&hb) == 0) {
                    if (sql_append(&hb, "SELECT DISTINCT directory, filename FROM code_index WHERE (") == 0 &&
                        build_query_filters_web(&hb, &patterns, &include, &exclude, &filters,
                                                &no_files, NULL, cmd.line_range, cmd.debug) == 0 &&
                        (cmd.definition < 0 ||
                         sql_append(&hb, " AND is_definition = %d", cmd.definition) == 0) &&
                        sql_append(&hb, " ORDER BY directory, filename LIMIT 3") == 0) {
                        wo_printf(&wo, "\nNRD_FILEHINT_SQL|%s", hb.sql);
                    }
                    free_sql_builder(&hb);
                }
                if (init_sql_builder(&hb) == 0) {
                    if (sql_append(&hb, "SELECT COUNT(*) FROM (SELECT DISTINCT directory, filename "
                                        "FROM code_index WHERE (") == 0 &&
                        build_query_filters_web(&hb, &patterns, &include, &exclude, &filters,
                                                &no_files, NULL, cmd.line_range, cmd.debug) == 0 &&
                        (cmd.definition < 0 ||
                         sql_append(&hb, " AND is_definition = %d", cmd.definition) == 0) &&
                        sql_append(&hb, ")") == 0) {
                        wo_printf(&wo, "\nNRD_FILEHINT_COUNT_SQL|%s", hb.sql);
                    }
                    free_sql_builder(&hb);
                }
            }
            if (exclude.count > 0)
                emit_nrd_count_sql(&wo, "x", &patterns, &include, &no_ctx, &filters,
                                   &file_filter, cmd.line_range, cmd.definition, cmd.debug);
            /* Extensible columns: clear each populated filter in turn.  The -d
             * probe also clears the --def/--usage SQL injection (native folds
             * those into filters.is_definition, so clearing -d clears both). */
#define COLUMN(name, sql_type, c_type, width, full, compact, long_flag, short_flag, ...) \
            if (filters.name.count > 0) { \
                QueryFilters no_col = filters; \
                no_col.name.count = 0; \
                emit_nrd_count_sql(&wo, #short_flag, &patterns, &include, &exclude, &no_col, \
                                   &file_filter, cmd.line_range, cmd.definition, cmd.debug); \
            }
#define INT_COLUMN(name, sql_type, c_type, width, full, compact, long_flag, short_flag, ...) \
            if (filters.name.count > 0 || cmd.definition >= 0) { \
                QueryFilters no_col = filters; \
                no_col.name.count = 0; \
                emit_nrd_count_sql(&wo, #short_flag, &patterns, &include, &exclude, &no_col, \
                                   &file_filter, cmd.line_range, -1, cmd.debug); \
            }
#include "shared/column_schema.def"
#undef COLUMN
#undef INT_COLUMN
        }
    }

    if (cmd.verbose)
        wo_printf(&wo, "\nVERBOSE|1");
    wo_printf(&wo, "\nCOMPACT|%d", cmd.compact);
    if (cmd.debug)
        wo_printf(&wo, "\nDEBUG|1");
    /* Source-backed flags: the worker fetches files when NEEDS_SOURCE is set,
     * and qi_web_format renders -e/-C/-A/-B/--raw from the fetched content.
     * --raw alone fetches nothing (it only modifies -e/-C/-A/-B rendering). */
    if (cmd.expand || cmd.context_before > 0 || cmd.context_after > 0)
        wo_printf(&wo, "\nNEEDS_SOURCE|1");
    if (cmd.expand)
        wo_printf(&wo, "\nEXPAND|1");
    if (cmd.context_before > 0)
        wo_printf(&wo, "\nCONTEXT_BEFORE|%d", cmd.context_before);
    if (cmd.context_after > 0)
        wo_printf(&wo, "\nCONTEXT_AFTER|%d", cmd.context_after);
    if (cmd.raw)
        wo_printf(&wo, "\nRAW|1");
    wo_printf(&wo, "\nCOLUMNS|");
    if (cmd.column_count > 0) {
        for (int i = 0; i < cmd.column_count; i++) {
            if (i > 0) wo_printf(&wo, " ");
            wo_printf(&wo, "%s", cmd.column_names[i]);
        }
    } else {
        wo_printf(&wo, "line symbol");
#define SHOW_IF(flag, col_name, verbose_col) \
    if (cmd.verbose || (flag).show) wo_printf(&wo, " " col_name);
        SHOW_IF(cmd.cf.parent,     "parent",     1);
        SHOW_IF(cmd.cf.scope,       "scope",       1);
        SHOW_IF(cmd.cf.ns,          "namespace",   1);
        SHOW_IF(cmd.cf.modifier,    "modifier",    1);
        SHOW_IF(cmd.cf.clue,        "clue",        1);
        SHOW_IF(cmd.cf.type,        "type",        1);
        SHOW_IF(cmd.cf.definition,  "definition",  1);
#undef SHOW_IF
        wo_printf(&wo, " context");
    }
    emit_file_pattern_probes(&wo, &file_filter);

    /* Probe matches dropped by -f for the success-path footer. Runs the
     * unfiltered count and a directory-grouped excluded query; skipped for
     * modes/options that do not show the footer (raw, quiet, proximity,
     * --within, whose scope is applied later in JS). */
    if (file_filter.count > 0 && cmd.line_range < 0 && cmd.within_count == 0 &&
        !cmd.raw && !cmd.quiet) {
        emit_file_filter_excluded_probes(&wo, &patterns, &include, &exclude,
                                         &filters, &file_filter, cmd.definition, cmd.debug);
    }

    wo_printf(&wo, "\nERROR|OK");

    if (cmd.within_count > 0) {
        wo_printf(&wo, "\nWITHIN_SYMBOLS|");
        for (int i = 0; i < cmd.within_count; i++) {
            if (i > 0) wo_printf(&wo, " ");
            wo_printf(&wo, "%s", cmd.within_symbols[i]);
        }

        SqlQueryBuilder wb;
        if (init_sql_builder(&wb) == 0) {
            for (int i = 0; i < cmd.within_count; i++) {
                if (i > 0) sql_append(&wb, " UNION ALL ");
                char lower[SYMBOL_MAX_LENGTH];
                {
                    int li = 0;
                    const char *src = cmd.within_symbols[i];
                    while (src[li] && li < (int)sizeof(lower) - 1) {
                        lower[li] = (char)tolower((unsigned char)src[li]);
                        li++;
                    }
                    lower[li] = '\0';
                }
                char *escaped = sqlite3_mprintf("%q", lower);
                if (escaped) {
                    sql_append(&wb,
                        "SELECT directory, filename, source_location, %s FROM code_index "
                        "WHERE symbol = %s AND is_definition = 1 AND source_location IS NOT NULL",
                        escaped, escaped);
                    sqlite3_free(escaped);
                }
            }
            wo_printf(&wo, "\nWITHIN_SQL|%s", wb.sql);
            free_sql_builder(&wb);
        }
    }

    if (cmd.line_range >= 0)
        wo_printf(&wo, "\nLINE_RANGE|%d", cmd.line_range);

    free_sql_builder(&builder);

cleanup:
    /* Free allocations */
    for (int i = 0; i < file_filter.count; i++) {
        free(file_filter.patterns[i].directory);
        free(file_filter.patterns[i].filename);
        free(file_filter.patterns[i].raw);
    }
    for (int i = 0; i < patterns.count; i++) {
        free(patterns.patterns[i]);
    }
    free_command(&cmd);
    { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
}

/* =================================================================
 * Exported API 2: format raw rows as qi-style output
 *
 * build_info: output from qi_web_build (contains PATTERNS|, COLUMNS|,
 *             COMPACT|, VERBOSE|, LIMIT|)
 * rows_tsv:   tab-separated rows, one per line, all 14 DB columns
 *             canonical order: symbol|directory|filename|line|context|
 *             full_symbol|source_location|parent_symbol|scope|
 *             namespace|modifier|clue|type|is_definition
 * total:      total match count
 * shown:      number of rows actually shown
 * Returns:    malloc'd qi output string
 * ================================================================= */

/* Column spec for web output - mirrors CLI column_registry */
typedef struct {
    const char *name;           /* CLI name: "line", "symbol", "parent", etc. */
    const char *header;         /* Full header: "LINE", "SYMBOL", "PARENT" */
    const char *header_compact; /* Compact header: "LINE", "SYM", "PAR" */
    int tsv_index;              /* Index into the 14-field canonical TSV */
    int is_int;                 /* 1 = integer column */
} WebColSpec;

#define MAX_WEB_COLS 16
#define TSV_FIELDS 14

static const WebColSpec web_col_registry[] = {
    {"line",       "LINE",     "LINE",   3, 0},
    {"context",    "CONTEXT",  "CTX",    4, 0},
    {"symbol",     "SYMBOL",   "SYM",    5, 0},
    {"parent",     "PARENT",   "PAR",    7, 0},
    {"scope",      "SCOPE",    "SCOPE",  8, 0},
    {"namespace",  "NAMESPACE","NS",     9, 0},
    {"modifier",   "MODIFIER", "MOD",   10, 0},
    {"clue",       "CLUE",     "CLUE",  11, 0},
    {"type",       "TYPE",     "TYPE",  12, 0},
    {"definition", "DEF",      "D",     13, 1},
    {NULL, NULL, NULL, 0, 0}
};

static const WebColSpec *find_web_col(const char *name) {
    for (int i = 0; web_col_registry[i].name; i++) {
        if (strcmp(web_col_registry[i].name, name) == 0)
            return &web_col_registry[i];
    }
    return NULL;
}

static const WebColSpec *find_web_col_by_alias(const char *name) {
    const WebColSpec *col = find_web_col(name);
    if (col) return col;
    if (strcasecmp(name, "sym") == 0)  return find_web_col("symbol");
    if (strcasecmp(name, "ctx") == 0)  return find_web_col("context");
    if (strcasecmp(name, "par") == 0)  return find_web_col("parent");
    if (strcasecmp(name, "mod") == 0)  return find_web_col("modifier");
    if (strcasecmp(name, "ns") == 0)   return find_web_col("namespace");
    if (strcasecmp(name, "d") == 0)    return find_web_col("definition");
    return NULL;
}

/* Active column for display */
typedef struct {
    const WebColSpec *spec;
    int max_width;
} ActiveWebCol;

static int parse_one_tsv_line(char *line, char *fields[], int max_fields) {
    int fc = 0;
    char *tok = line;
    char *tab;
    while (fc < max_fields && (tab = strchr(tok, '\t')) != NULL) {
        *tab = '\0';
        fields[fc++] = tok;
        tok = tab + 1;
    }
    if (fc < max_fields) fields[fc++] = tok;
    return fc;
}

/* Parse a line like "COLUMNS|line symbol context" into an ActiveWebCol array.
 * Returns number of columns parsed. */
static int build_active_columns(const char *build_info, int compact,
                                ActiveWebCol *active, int max_cols) {
    const char *cols_line = NULL;
    {
        const char *p = build_info;
        while (p) {
            if (strncmp(p, "COLUMNS|", 8) == 0) {
                cols_line = p + 8;
                break;
            }
            p = strchr(p, '\n');
            if (p) p++;
        }
        if (cols_line) {
            const char *end = strchr(cols_line, '\n');
            size_t len = end ? (size_t)(end - cols_line) : strlen(cols_line);
            if (len < 4096) {
                static char buf[4096];
                memcpy(buf, cols_line, len);
                buf[len] = '\0';
                cols_line = buf;
            } else {
                cols_line = NULL;
            }
        }
    }
    if (!cols_line || !cols_line[0]) return 0;

    int count = 0;
    char *saveptr;
    char line_buf[4096];
    strncpy(line_buf, cols_line, sizeof(line_buf) - 1);
    line_buf[sizeof(line_buf) - 1] = '\0';

    char *token = strtok_r(line_buf, " ", &saveptr);
    while (token && count < max_cols) {
        const WebColSpec *spec = find_web_col_by_alias(token);
        if (spec) {
            /* Seed width from the header only (no minimum floor); the
             * first-pass data scan grows it to max(header, data), matching
             * the CLI's update_column_widths(). */
            active[count].spec = spec;
            active[count].max_width = (int)strlen(compact ? spec->header_compact : spec->header);
            count++;
        }
        token = strtok_r(NULL, " ", &saveptr);
    }
    return count;
}

/* Find a line starting with "KEY|" in build_info, return pointer to value portion */
static const char *find_build_line(const char *build_info, const char *key) {
    size_t klen = strlen(key);
    const char *p = build_info;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '|')
            return p + klen + 1;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return NULL;
}

/* Parse a key|value line from build_info, return 1 if value=="1" */
static int parse_flag(const char *build_info, const char *key) {
    const char *val = find_build_line(build_info, key);
    return val && val[0] == '1';
}

/* Print the ALT_WARN* teaching-warning lines captured at parse time (grep-style
 * alternation).  Native emits these on stderr; the web bridge has one output
 * stream, so they lead the output -- and print even under -q, matching stderr's
 * survival of quiet mode. */
static void print_alt_warning(WebOutput *wo, const char *build_info) {
    static const char *keys[] = { "ALT_WARN1", "ALT_WARN2", "ALT_WARN3" };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *val = find_build_line(build_info, keys[i]);
        if (!val) continue;
        const char *end = strchr(val, '\n');
        size_t len = end ? (size_t)(end - val) : strlen(val);
        wo_printf(wo, "%.*s\n", (int)len, val);
    }
}

/* Parse patterns string from build_info */
static void parse_patterns(const char *build_info, char *out, size_t out_size) {
    const char *val = find_build_line(build_info, "PATTERNS");
    if (val) {
        const char *end = strchr(val, '\n');
        size_t len = end ? (size_t)(end - val) : strlen(val);
        if (len < out_size) {
            memcpy(out, val, len);
            out[len] = '\0';
        }
    }
}

static int parse_int_value(const char *build_info, const char *key);
static void print_file_filter_warnings_web(WebOutput *wo, const char *build_info);
static void print_file_filter_excluded_hint_web(WebOutput *wo, const char *build_info, int total);

/* Print every pre-rendered "HDR|<text>" line from build_info, in order, each on
 * its own line.  qi_web_build composes these from the parsed include/exclude
 * context types and column filters (where the structures live), so the format
 * side just echoes them -- mirroring the native CLI's post-"Searching for:"
 * filter header (query-index.c main()). */
static void print_hdr_lines(WebOutput *wo, const char *build_info) {
    const char *p = build_info;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len == 5 && strncmp(p, "HDR|\x01", 5) == 0) {
            /* File-filter sentinel: expand using FILE_FILTER_COUNT (supplied by
             * the JS worker, which runs FILE_FILTER_COUNT_SQL).  Mirrors native
             * query-index.c: pluralized count line + suggestions when zero. */
            int fc = parse_int_value(build_info, "FILE_FILTER_COUNT");
            char file_word[16];
            if (fc == 1) snprintf(file_word, sizeof(file_word), "file");
            else pluralize_common_word("file", file_word, sizeof(file_word));
            wo_printf(wo, "Filtering by file: %d %s matched\n", fc, file_word);
            if (fc == 0) {
                wo_printf(wo, "\nNo files matched. Try:\n");
                wo_printf(wo, "  -f filename.ext       Match specific filename (e.g., -f database.c)\n");
                wo_printf(wo, "  -f .ext               Match by extension (e.g., -f .c for all .c files)\n");
                wo_printf(wo, "  -f dir/               Match all files in directory (e.g., -f shared/)\n");
                wo_printf(wo, "  -f %%pattern%%          Use %% wildcards (e.g., -f shared/%%.c)\n");
                wo_printf(wo, "\n");
            }
        } else if (len == 5 && strncmp(p, "HDR|\x02", 5) == 0) {
            /* Within sentinel: expand from WITHIN_SYMBOLS + WITHIN_COUNT.
             * Mirrors native query-index.c: "Within symbol(s): <syms> (N
             * instance(s))" with both words pluralized independently. */
            const char *syms = find_build_line(build_info, "WITHIN_SYMBOLS");
            const char *send = syms ? strchr(syms, '\n') : NULL;
            int slen = syms ? (int)(send ? (send - syms) : (int)strlen(syms)) : 0;
            /* symbol count = whitespace-separated token count in WITHIN_SYMBOLS */
            int sym_count = 0;
            for (int k = 0; k < slen; k++) {
                if (syms[k] != ' ' && (k == 0 || syms[k - 1] == ' ')) sym_count++;
            }
            int wc = parse_int_value(build_info, "WITHIN_COUNT");
            char symbol_word[16];
            if (sym_count == 1) snprintf(symbol_word, sizeof(symbol_word), "symbol");
            else pluralize_common_word("symbol", symbol_word, sizeof(symbol_word));
            char instance_word[16];
            if (wc == 1) snprintf(instance_word, sizeof(instance_word), "instance");
            else pluralize_common_word("instance", instance_word, sizeof(instance_word));
            wo_printf(wo, "Within %s: %.*s (%d %s)\n",
                      symbol_word, slen, syms ? syms : "", wc, instance_word);
        } else if (len > 4 && strncmp(p, "HDR|", 4) == 0) {
            wo_printf(wo, "%.*s\n", (int)(len - 4), p + 4);
        }
        if (!nl) break;
        p = nl + 1;
    }
}

/* Parse an integer "KEY|N" line from build_info; returns 0 if absent. */
static int parse_int_value(const char *build_info, const char *key) {
    const char *val = find_build_line(build_info, key);
    return val ? atoi(val) : 0;
}

/* Build the canonical filepath for a row from its directory + filename fields.
 * This formula is the lookup key for fetched source, so the JS worker MUST
 * construct file paths identically (see QI_WEB_FILE_PLAN.md). */
static void build_row_filepath(const char *dir, const char *file, char *out, size_t n) {
    if (dir[0] && dir[strlen(dir) - 1] != '/')
        snprintf(out, n, "%s/%s", dir, file);
    else
        snprintf(out, n, "%s%s", dir, file);
}

/* -- Source blob: path -> file content, parsed from the worker's fetch --
 *
 * Wire format (NUL-framed, written straight into a WASM heap buffer by the
 * worker -- see marshalSources() in qi-worker.js):
 *     <path>\0<content>\0   (repeated for each present file)
 *
 * The buffer is owned by the worker (it _malloc's it and _free's it after the
 * call); we parse in place, storing pointers INTO the buffer rather than
 * copying each file's content.  Content is NUL-terminated by the framing, so
 * the render twins consume it as an ordinary C string with no extra copy.
 * NUL framing means content carries no embedded NULs -- fine for text source,
 * same constraint the ccall string boundary imposed before. */
typedef struct { const char *path; const char *content; } SourceFile;
typedef struct { SourceFile *files; int count; int last_hit; } SourceMap;

static SourceMap source_map_parse(const char *blob, int blob_len) {
    SourceMap m = { NULL, 0, 0 };
    if (!blob || blob_len <= 0) return m;

    const char *end = blob + blob_len;
    int cap = 8;
    m.files = malloc((size_t)cap * sizeof(*m.files));
    if (!m.files) return m;

    const char *p = blob;
    while (p < end) {
        const char *path = p;
        const char *pz = memchr(p, '\0', (size_t)(end - p));
        if (!pz) break;                                  /* path not terminated */

        const char *content = pz + 1;
        if (content > end) break;
        const char *cz = memchr(content, '\0', (size_t)(end - content));
        if (!cz) break;                                  /* content not terminated */

        if (m.count == cap) {
            int ncap = cap * 2;
            SourceFile *nf = realloc(m.files, (size_t)ncap * sizeof(*m.files));
            if (!nf) break;
            m.files = nf;
            cap = ncap;
        }
        m.files[m.count].path = path;       /* pointers into the worker's buffer */
        m.files[m.count].content = content; /* NUL-terminated in place */
        m.count++;

        p = cz + 1;
    }
    return m;
}

/* Returns the NUL-terminated content for path, or NULL if not present
 * (e.g. the worker could not fetch it -- the render twins then emit the
 * same "could not read file" warning the native CLI prints). */
static const char *source_map_get(SourceMap *m, const char *path) {
    if (m->count == 0) return NULL;
    /* Rows arrive grouped by file (ORDER BY directory, filename, line), so the
     * previous hit is almost always the right file -- check it before scanning
     * (same idea as toc-web.c's last_idx cache). */
    if (m->last_hit < m->count && strcmp(m->files[m->last_hit].path, path) == 0)
        return m->files[m->last_hit].content;
    for (int i = 0; i < m->count; i++) {
        if (strcmp(m->files[i].path, path) == 0) {
            m->last_hit = i;
            return m->files[i].content;
        }
    }
    return NULL;
}

static void source_map_free(SourceMap *m) {
    /* path/content point into the worker-owned heap buffer; only the index
     * array is ours to free. */
    free(m->files);
    m->files = NULL;
    m->count = 0;
}

/* Print a labeled, runnable "SQL: [Label] <query>" line from a build_info key,
 * if that key is present.  Unlike native --debug (which shows the '?'-bound
 * prepared-statement form), the web shows the actual inlined SQL it executes,
 * so a user who downloaded the .db can paste each query into sqlite3 and
 * reproduce exactly what is shown above it.  The pipeline supplies the executed
 * strings (with LIMIT / --within scope already applied) under DEBUG_* keys. */
static void print_debug_sql(WebOutput *wo, const char *build_info,
                            const char *label, const char *key) {
    const char *p = find_build_line(build_info, key);
    if (!p) return;
    const char *end = strchr(p, '\n');
    int len = (int)(end ? (size_t)(end - p) : strlen(p));
    wo_printf(wo, "SQL: %s %.*s\n", label, len, p);
}

/* Expand a stored (compact) context value to its full display name when not in
 * compact mode -- the twin of native query-index.c display_context().  The DB
 * stores compact codes (e.g. "FUNC"); --full renders them in full ("FUNCTION").
 * Returns a static string from context_to_string (safe to keep), or the input
 * unchanged in compact mode.  Note: column widths are still measured from the
 * compact value (see build_active_columns + the first-pass scan), so a full
 * name longer than the column overflows -- exactly as native does. */
static const char *display_context_web(const char *ctx, int compact) {
    if (compact || !ctx) return ctx;
    char upper[CONTEXT_TYPE_MAX_LENGTH];
    snprintf(upper, sizeof(upper), "%s", ctx);
    to_upper(upper);
    return context_to_string(string_to_context(upper), 0);
}

EMSCRIPTEN_KEEPALIVE
char *qi_web_format(const char *build_info, const char *rows_tsv,
                    int total, int shown,
                    const char *sources_blob, int sources_len,
                    int suppress_header) {
    /* `shown` is part of the ccall ABI (the pipeline passes rows.length) but
     * the formatter recomputes its own row_count after per-file limiting. */
    (void)shown;

    WebOutput wo;
    if (wo_init(&wo) != 0) return strdup("Error: out of memory.");

    int compact = parse_flag(build_info, "COMPACT");
    int raw = parse_flag(build_info, "RAW");
    int quiet = parse_flag(build_info, "QUIET");
    int needs_source = parse_flag(build_info, "NEEDS_SOURCE");
    int expand = parse_flag(build_info, "EXPAND");
    int ctx_before = parse_int_value(build_info, "CONTEXT_BEFORE");
    int ctx_after = parse_int_value(build_info, "CONTEXT_AFTER");
    int limit_per_file = parse_int_value(build_info, "LIMIT_PER_FILE");

    SourceMap sources = { NULL, 0, 0 };
    if (needs_source) sources = source_map_parse(sources_blob, sources_len);

    /* Build active column list from COLUMNS| metadata */
    ActiveWebCol active[MAX_WEB_COLS];
    int num_cols = build_active_columns(build_info, compact, active, MAX_WEB_COLS);
    if (num_cols == 0) {
        source_map_free(&sources);
        wo_free(&wo);
        return strdup("Error: no columns configured.");
    }

    /* Search header */
    char patterns_buf[4096] = "";
    parse_patterns(build_info, patterns_buf, sizeof(patterns_buf));

    if (!suppress_header)
        print_file_filter_warnings_web(&wo, build_info);

    /* --raw suppresses all non-source framing (header, table, stats).
     * suppress_header additionally drops just the search/filter header: used by
     * the no-results partial-match retry, where the header was already printed
     * by the first (zero-row) pass -- mirroring native's `goto retry_query`,
     * which re-runs the query without reprinting "Searching for:". */
    if (!raw && !suppress_header) {
        print_alt_warning(&wo, build_info);
        /* "Searching for:" then the filter header lines, matching the native CLI
         * (no leading blank line -- dropped in the main-branch UX cleanup).  The
         * blank before the table is emitted with the table below.  Quiet mode
         * drops this banner but keeps the --debug SQL below: -q strips stdout
         * chrome, while native --debug writes to stderr, unaffected by -q. */
        if (!quiet) {
            wo_printf(&wo, "Searching for: %s\n", patterns_buf);
            print_hdr_lines(&wo, build_info);
        }
        /* --debug: show the runnable SQL the web executes, labeled and ordered by
         * execution (scope-resolving lookups first, then the main query).  The
         * [Get total count] / [Get context summary] queries print later, next to
         * the totals/breakdown they produce.  See print_debug_sql(). */
        if (parse_flag(build_info, "DEBUG")) {
            print_debug_sql(&wo, build_info, "[Within lookup]", "DEBUG_WITHIN_SQL");
            print_debug_sql(&wo, build_info, "[File filter count]", "DEBUG_FILE_FILTER_SQL");
            print_debug_sql(&wo, build_info, "[Main query]", "DEBUG_MAIN_SQL");
        }
    }

    if (!rows_tsv || !rows_tsv[0]) {
        /* Zero rows: print nothing here.  The pipeline follows up with
         * qi_web_format_no_results, which prints the diagnostics first and the
         * blunt "0 matches" verdict LAST, mirroring native's reordered
         * no-match path. */
        source_map_free(&sources);
        { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
    }

    /* First pass: compute max column widths from data (table framing only) */
    if (!raw) {
    if (!quiet) wo_printf(&wo, "\n");   /* blank line before the table (native print_table_header) */
    {
        char *scan_copy = strdup(rows_tsv);
        if (scan_copy) {
            char *sp = scan_copy;
            while (*sp) {
                char *nl = strchr(sp, '\n');
                if (nl) *nl = '\0';

                char *fields[TSV_FIELDS] = {NULL};
                parse_one_tsv_line(sp, fields, TSV_FIELDS);

                for (int ci = 0; ci < num_cols; ci++) {
                    int ti = active[ci].spec->tsv_index;
                    const char *val = (ti < TSV_FIELDS && fields[ti]) ? fields[ti] : "";
                    int w = (int)strlen(val);
                    if (w > active[ci].max_width) active[ci].max_width = w;
                }

                if (nl) sp = nl + 1;
                else break;
            }
            free(scan_copy);
        }
    }

    /* Header row */
    for (int ci = 0; ci < num_cols; ci++) {
        if (ci > 0) wo_printf(&wo, " | ");
        const char *hdr = compact ? active[ci].spec->header_compact : active[ci].spec->header;
        wo_printf(&wo, "%-*s", active[ci].max_width, hdr);
    }
    wo_printf(&wo, "\n");

    /* Separator row (decoration; suppressed in quiet mode) */
    if (!quiet) {
        for (int ci = 0; ci < num_cols; ci++) {
            if (ci > 0) wo_printf(&wo, "-+-");
            for (int w = 0; w < active[ci].max_width; w++) wo_printf(&wo, "-");
        }
        wo_printf(&wo, "\n");
    }
    }  /* end if (!raw) table framing */

    /* Second pass: output rows with file grouping, then any source block */
    int row_count = 0;  /* rows actually displayed (after per-file filtering) */
    int n_skipped_expand = 0;  /* Non-definition rows skipped by -e */
    {
        char *rows_copy = strdup(rows_tsv);
        if (!rows_copy) {
            source_map_free(&sources);
            wo_free(&wo);
            return strdup("Error: out of memory.");
        }

        /* Search patterns to highlight in context output (mutates patterns_buf,
         * which is no longer needed after the "Searching for:" header). */
        char *hl_patterns[MAX_PATTERNS];
        int hl_count = 0;
        {
            char *sp2;
            char *t = strtok_r(patterns_buf, " ", &sp2);
            while (t && hl_count < MAX_PATTERNS) {
                hl_patterns[hl_count++] = t;
                t = strtok_r(NULL, " ", &sp2);
            }
        }

        char current_file[PATH_MAX_LENGTH] = "";
        char *line_ptr = rows_copy;
        int current_file_count = 0;

        while (*line_ptr) {
            char *nl = strchr(line_ptr, '\n');
            if (nl) *nl = '\0';

            char *fields[TSV_FIELDS] = {NULL};
            parse_one_tsv_line(line_ptr, fields, TSV_FIELDS);

            const char *dir  = fields[1] ? fields[1] : "";
            const char *file = fields[2] ? fields[2] : "";
            char filepath[PATH_MAX_LENGTH];
            build_row_filepath(dir, file, filepath, sizeof(filepath));

            /* Reset per-file counter when the file changes */
            if (strcmp(filepath, current_file) != 0)
                current_file_count = 0;

            /* Skip rows that exceed the per-file display limit */
            if (limit_per_file > 0 && current_file_count >= limit_per_file) {
                if (nl) line_ptr = nl + 1;
                else break;
                continue;
            }

            if (!raw) {
                /* File-group header on change */
                if (strcmp(filepath, current_file) != 0) {
                    if (current_file[0]) wo_printf(&wo, "\n");
                    wo_printf(&wo, "%s:\n", filepath);
                    snprintf(current_file, sizeof(current_file), "%s", filepath);
                }
                /* Selected columns */
                for (int ci = 0; ci < num_cols; ci++) {
                    if (ci > 0) wo_printf(&wo, " | ");
                    int ti = active[ci].spec->tsv_index;
                    const char *val = (ti < TSV_FIELDS && fields[ti]) ? fields[ti] : "";
                    /* --full expands the context column value (FUNC -> FUNCTION);
                     * width was measured from the compact value, so it may
                     * overflow, matching native display_context behavior. */
                    if (strcmp(active[ci].spec->name, "context") == 0)
                        val = display_context_web(val, compact);
                    wo_printf(&wo, "%-*s", active[ci].max_width, val);
                }
                wo_printf(&wo, "\n");
            } else {
                /* In raw mode still need to track the current file for the
                 * per-file counter; filepath is only stored inside !raw above */
                snprintf(current_file, sizeof(current_file), "%s", filepath);
            }

            /* Source expansion / context lines.  The twin decides per row what
             * to render (-e only for definitions, -C/-A/-B otherwise); a missing
             * file (content == NULL) yields the CLI's "could not read" warning. */
            if (needs_source) {
                const char *content = source_map_get(&sources, filepath);
                int line_no = fields[3] ? atoi(fields[3]) : 0;
                int is_def  = fields[13] ? atoi(fields[13]) : 0;
                const char *srcloc = fields[6] ? fields[6] : "";
                print_expansion_or_context_web(&wo, content, filepath,
                    line_no, srcloc, is_def, expand, ctx_before, ctx_after,
                    hl_patterns, hl_count, raw);

                if (expand && is_def != 1) n_skipped_expand++;
            }

            row_count++;
            current_file_count++;
            if (nl) line_ptr = nl + 1;
            else break;
        }
        free(rows_copy);
    }

    /* Warn when -e skipped non-expandable rows (usages, not definitions).
     * In raw mode these rows produce no output at all, which looks like a bug.
     * Native emits this on stderr; the web bridge has one stream, so it lands
     * between the rows and the footer. */
    if (n_skipped_expand > 0) {
        if (n_skipped_expand == row_count) {
            wo_printf(&wo, "No expandable definitions found: all %d result%s %s not a definition. "
                    "Try -i func/class to narrow, or remove -e.\n",
                    n_skipped_expand, n_skipped_expand == 1 ? "" : "s",
                    n_skipped_expand == 1 ? "is" : "are");
        } else {
            wo_printf(&wo, "%d result%s not expanded (not a definition). "
                    "Try -i func/class to narrow.\n",
                    n_skipped_expand, n_skipped_expand == 1 ? "" : "s");
        }
    }

    if (!raw) {
        /* The total-count query, printed right above the total it produced. */
        if (parse_flag(build_info, "DEBUG"))
            print_debug_sql(&wo, build_info, "[Get total count]", "DEBUG_COUNT_SQL");
        if (quiet) {
            /* Quiet mode: emit nothing except a terse notice when a limit
             * clipped results, so the user still knows the output was
             * truncated (mirrors native print_summary_stats). */
            if (total > row_count)
                wo_printf(&wo, "... %d matches, showing %d\n", total, row_count);
        } else {
            char match_word[16];
            if (total == 1) snprintf(match_word, sizeof(match_word), "match");
            else pluralize_common_word("match", match_word, sizeof(match_word));
            wo_printf(&wo, "\nFound %d %s", total, match_word);
            if (total > row_count) {
                wo_printf(&wo, " (showing first %d)", row_count);
            }
            wo_printf(&wo, "\n");
            print_file_filter_excluded_hint_web(&wo, build_info, total);
        }
    }

    source_map_free(&sources);
    { char *r = wo_steal(&wo); return r ? r : strdup("ERROR|out of memory"); }
}

/* Formats the "Results CTX Totals: COM (N), VAR (N), ..." + Tip line.
 * context_tsv: newline-separated rows of "context_name\tcount".
 * Called separately (mirroring the CLI's get_context_summary()) only when
 * results are truncated; caller decides whether to invoke it.
 * debug_sql: when non-empty (--debug), the runnable context-summary query, shown
 * as a "SQL: [Get context summary] ..." line above the breakdown. */
EMSCRIPTEN_KEEPALIVE
char *qi_web_format_breakdown(const char *context_tsv, const char *debug_sql) {
    WebOutput wo;
    if (wo_init(&wo) != 0) return strdup("Error: out of memory.");

    if (debug_sql && debug_sql[0])
        wo_printf(&wo, "SQL: [Get context summary] %s\n", debug_sql);
    wo_printf(&wo, "Results CTX Totals: ");
    int first = 1;
    const char *p = context_tsv ? context_tsv : "";
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t row_len = nl ? (size_t)(nl - p) : strlen(p);
        if (row_len == 0) { p = nl ? nl + 1 : p + strlen(p); continue; }

        const char *tab = memchr(p, '\t', row_len);
        if (tab) {
            size_t ctx_len = (size_t)(tab - p);
            char ctx_name[64];
            size_t copy_len = ctx_len < sizeof(ctx_name) - 1 ? ctx_len : sizeof(ctx_name) - 1;
            memcpy(ctx_name, p, copy_len);
            ctx_name[copy_len] = '\0';

            const char *compact = map_context_web(ctx_name);
            if (!compact) compact = ctx_name;

            const char *cnt_start = tab + 1;
            size_t cnt_len = row_len - ctx_len - 1;
            char cnt_buf[32];
            size_t cnt_copy = cnt_len < sizeof(cnt_buf) - 1 ? cnt_len : sizeof(cnt_buf) - 1;
            memcpy(cnt_buf, cnt_start, cnt_copy);
            cnt_buf[cnt_copy] = '\0';

            if (!first) wo_printf(&wo, ", ");
            wo_printf(&wo, "%s (%s)", compact, cnt_buf);
            first = 0;
        }

        p = nl ? nl + 1 : p + row_len;
    }
    wo_printf(&wo, "\nTip: Use -i CTX to narrow results\n");

    { char *r = wo_steal(&wo); return r ? r : strdup("Error: out of memory."); }
}

/* Print the actual file paths where matches live (ignoring the -f filter),
 * from the NRD_FILEHINT_* lines the pipeline ran.  Web port of
 * print_file_filter_hint() in query-index.c. */
static void print_file_filter_hint_web(WebOutput *body, const char *build_info) {
    int total_files = parse_int_value(build_info, "NRD_FILEHINT_TOTAL");
    if (total_files <= 0) return;
    const char *rows = find_build_line(build_info, "NRD_FILEHINT_ROWS");
    if (!rows) return;

    const char *line_end = strchr(rows, '\n');
    const char *end = line_end ? line_end : rows + strlen(rows);
    int shown = 0;
    const char *p = rows;
    while (p < end) {
        const char *tab = memchr(p, '\t', (size_t)(end - p));
        size_t len = tab ? (size_t)(tab - p) : (size_t)(end - p);
        if (len > 0) {
            if (shown == 0) { wo_printf(body, "  Match found at: "); }
            else            { wo_printf(body, "                  "); }
            wo_printf(body, "%.*s\n", (int)len, p);
            shown++;
        }
        p = tab ? tab + 1 : end;
    }

    if (total_files > shown && shown > 0) {
        wo_printf(body, "                  ... plus %d other %s\n",
                  total_files - shown, total_files - shown == 1 ? "file" : "files");
    }
}

static void copy_build_value(const char *val, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!val) return;
    const char *end = strchr(val, '\n');
    size_t len = end ? (size_t)(end - val) : strlen(val);
    if (len >= out_size) len = out_size - 1;
    memcpy(out, val, len);
    out[len] = '\0';
}

/* Print the unmatched -f pattern warnings from the worker's probe results.
 * Absent result lines mean the worker did not run the probes, so nothing is
 * claimed. Mirrors native warn_unmatched_file_patterns(). */
static void print_file_filter_warnings_web(WebOutput *wo, const char *build_info) {
    int count = parse_int_value(build_info, "FILE_FILTER_PATTERN_COUNT");
    for (int i = 0; i < count; i++) {
        char key[64];
        snprintf(key, sizeof(key), "FILE_FILTER_PATTERN_%d", i);
        const char *raw_val = find_build_line(build_info, key);
        if (!raw_val) continue;
        char raw[PATH_MAX_LENGTH];
        copy_build_value(raw_val, raw, sizeof(raw));

        snprintf(key, sizeof(key), "FILE_FILTER_CHECK_%d", i);
        const char *check = find_build_line(build_info, key);
        if (!check || atoi(check) != 0) continue;

        wo_printf(wo, "Warning: -f pattern '%s' matches no indexed file.\n", raw);

        snprintf(key, sizeof(key), "FILE_FILTER_DIR_%d", i);
        if (parse_int_value(build_info, key) > 0) {
            wo_printf(wo, "  A directory named '%s' exists. Use -f %s/ to match it and its subdirectories.\n",
                      raw, raw);
        }
    }
}

/* Footer line for matches dropped by -f on a successful query. Reads the
 * unfiltered count and capped directory groups round-tripped by the worker.
 * Mirrors native print_file_filter_excluded_hint(). */
static void print_file_filter_excluded_hint_web(WebOutput *wo, const char *build_info,
                                                int total) {
    if (parse_flag(build_info, "RAW") || parse_flag(build_info, "QUIET")) return;
    if (find_build_line(build_info, "LINE_RANGE")) return;

    const char *unfiltered_val = find_build_line(build_info, "FILE_FILTER_UNFILTERED_TOTAL");
    if (!unfiltered_val) return;
    int unfiltered = atoi(unfiltered_val);
    int excluded = unfiltered - total;
    if (excluded <= 0) return;

    const char *rows_val = find_build_line(build_info, "FILE_FILTER_EXCLUDED_DIRS");
    if (!rows_val) return;
    char rows[8192];
    copy_build_value(rows_val, rows, sizeof(rows));

    char dirs[3][DIRECTORY_MAX_LENGTH];
    int counts[3];
    int shown = 0;
    int shown_total = 0;
    char *saveptr = NULL;
    char *tok = strtok_r(rows, "\t", &saveptr);
    while (tok && shown < 3) {
        char *cnt = strtok_r(NULL, "\t", &saveptr);
        if (!cnt) break;
        snprintf(dirs[shown], sizeof(dirs[shown]), "%s", tok);
        counts[shown] = atoi(cnt);
        shown_total += counts[shown];
        shown++;
        tok = strtok_r(NULL, "\t", &saveptr);
    }
    if (shown == 0) return;

    wo_printf(wo, "\n%d more in %s", counts[0], dirs[0]);
    for (int i = 1; i < shown; i++) {
        wo_printf(wo, ", %d more in %s", counts[i], dirs[i]);
    }
    wo_printf(wo, " (excluded by -f)\n");

    int remainder = excluded - shown_total;
    if (remainder > 0) {
        wo_printf(wo, "... plus %d more %s in other directories\n",
                  remainder, remainder == 1 ? "match" : "matches");
    }
}

/* When every match was excluded by filters, name WHICH filter is responsible
 * so the user drops the right one instead of all of them.  Web port of
 * diagnose_filter_exclusion() in query-index.c: the per-filter recovery counts
 * were computed by the pipeline from the NRD_SQL_<flag> probes emitted by
 * qi_web_build and handed back as NRD_CNT_<flag> lines in build_info (absent
 * lines read as 0, so a missing probe can never become a culprit).
 * `pattern_total` is the single pattern's filter-free match count (the exact
 * count from counts_tsv, native's count_pattern_matches). */
static void diagnose_filter_exclusion_web(WebOutput *body, const char *build_info,
                                          char *const pat[], int pat_count,
                                          long pattern_total) {
    typedef struct { char flag[8]; int count; } CulpritEntry;
    CulpritEntry culprits[16];
    int n_culprits = 0;

    /* Per-flag culprit candidates: -i, -f, then the extensible columns.  -x is
     * special (clearing it would re-add what the user deliberately removed). */
    static const char *suffixes[] = { "i", "f",
#define COLUMN(name, sql_type, c_type, width, full, compact, long_flag, short_flag, ...) #short_flag,
#define INT_COLUMN(name, sql_type, c_type, width, full, compact, long_flag, short_flag, ...) #short_flag,
#include "shared/column_schema.def"
#undef COLUMN
#undef INT_COLUMN
    };
    int n_no_file = 0;
    for (size_t s = 0; s < sizeof(suffixes) / sizeof(suffixes[0]); s++) {
        char key[24];
        snprintf(key, sizeof(key), "NRD_CNT_%s", suffixes[s]);
        int n = parse_int_value(build_info, key);
        if (n > 0 && n_culprits < (int)(sizeof(culprits) / sizeof(culprits[0]))) {
            snprintf(culprits[n_culprits].flag, sizeof(culprits[n_culprits].flag),
                     "-%s", suffixes[s]);
            culprits[n_culprits].count = n;
            n_culprits++;
        }
        if (strcmp(suffixes[s], "f") == 0) n_no_file = n;
    }
    int n_no_exclude = parse_int_value(build_info, "NRD_CNT_x");

    /* Sort by count descending so the most impactful culprit comes first. */
    for (int i = 0; i < n_culprits - 1; i++)
        for (int j = i + 1; j < n_culprits; j++)
            if (culprits[j].count > culprits[i].count) {
                CulpritEntry tmp = culprits[i]; culprits[i] = culprits[j]; culprits[j] = tmp;
            }

    int single = (pat_count == 1);

    if (n_culprits == 1) {
        /* Single culprit: keep the existing terse style. */
        if (single)
            wo_printf(body, "'%s': %d %s excluded by %s. Re-run without %s to see them.\n",
                   pat[0], culprits[0].count, culprits[0].count == 1 ? "match" : "matches",
                   culprits[0].flag, culprits[0].flag);
        else
            wo_printf(body, "Matches exist but were excluded by %s. Re-run without %s to see them.\n",
                   culprits[0].flag, culprits[0].flag);
        if (n_no_file > 0)
            print_file_filter_hint_web(body, build_info);
    } else if (n_culprits > 1) {
        /* Multiple culprits: total count, then each flag's independent recovery count. */
        if (single) {
            wo_printf(body, "'%s': %ld %s excluded by filters",
                   pat[0], pattern_total, pattern_total == 1 ? "match" : "matches");
        } else {
            wo_printf(body, "Matches excluded by multiple filters");
        }
        for (int i = 0; i < n_culprits; i++)
            wo_printf(body, "; remove %s to show %d %s",
                   culprits[i].flag, culprits[i].count,
                   culprits[i].count == 1 ? "match" : "matches");
        wo_printf(body, ".\n");
        if (n_no_file > 0)
            print_file_filter_hint_web(body, build_info);
    } else if (n_no_exclude > 0) {
        /* Only clearing -x recovers matches. */
        if (single) {
            wo_printf(body, "'%s': %d %s excluded by -x. Remove -x to see them.\n",
                   pat[0], n_no_exclude, n_no_exclude == 1 ? "match" : "matches");
        } else {
            wo_printf(body, "%d result%s excluded by -x. Remove -x to see them.\n",
                   n_no_exclude, n_no_exclude == 1 ? "" : "s");
        }
    } else {
        /* No single filter explains it -- a combination did. Suggest unfiltered. */
        if (single) {
            wo_printf(body, "'%s' has %ld matches, all excluded by filters.\n",
                   pat[0], pattern_total);
        } else {
            wo_printf(body, "All patterns exist, but all matches were excluded by filters.\n");
        }
        wo_printf(body, "Re-run without filters to see them:\n  qi");
        for (int i = 0; i < pat_count; i++) {
            wo_printf(body, " %s", pat[i]);
        }
        wo_printf(body, "\n");
    }
}

/* Formats the zero-results diagnostics, mirroring query-index.c's no-match path.
 * Inputs:
 *   build_info   the qi_web_build result (NR_PATTERNS, HAS_FILTERS, LINE_RANGE).
 *   counts_tsv   one "exact\twild" line per pattern, in NR_PATTERNS order; wild
 *                is -1 when the pattern carries a '%' (no partial-match probe).
 * Output: first line "RETRY|<idx>" -- the pattern index the pipeline should
 *   re-run wildcarded (NR_RETRY_SQL), or -1 for none -- followed by the
 *   diagnostics text, ending with the "0 matches" verdict (printed last so the
 *   actionable line leads, mirroring native's reordered no-match path).  The host-only "Note: keyword/stopword/too short"
 *   diagnostics are intentionally omitted (they need the language word lists,
 *   absent in the WASM build); such patterns are treated as valid here. */
EMSCRIPTEN_KEEPALIVE
char *qi_web_format_no_results(const char *build_info, const char *counts_tsv) {
    WebOutput wo;
    if (wo_init(&wo) != 0) return strdup("RETRY|-1\n");

    char pats_buf[4096] = "";
    {
        const char *val = find_build_line(build_info, "NR_PATTERNS");
        if (val) {
            const char *end = strchr(val, '\n');
            size_t len = end ? (size_t)(end - val) : strlen(val);
            if (len < sizeof(pats_buf)) { memcpy(pats_buf, val, len); pats_buf[len] = '\0'; }
        }
    }
    int has_filters = parse_flag(build_info, "HAS_FILTERS");
    int has_line_range = (find_build_line(build_info, "LINE_RANGE") != NULL);

    /* Tokenize patterns (space-separated, no embedded spaces in symbols). */
    char *pat[MAX_PATTERNS];
    int pat_count = 0;
    {
        char *tok = strtok(pats_buf, " ");
        while (tok && pat_count < MAX_PATTERNS) { pat[pat_count++] = tok; tok = strtok(NULL, " "); }
    }

    WebOutput body;
    if (wo_init(&body) != 0) { wo_free(&wo); return strdup("RETRY|-1\n"); }

    int retry_idx = -1;
    int all_matched = 1;
    long exact0 = 0;  /* first pattern's filter-free count (count_pattern_matches) */

    const char *cp = counts_tsv ? counts_tsv : "";
    for (int i = 0; i < pat_count; i++) {
        /* Parse this pattern's "exact\twild" line. */
        long exact = 0, wild = -1;
        if (cp && *cp) {
            exact = atol(cp);
            const char *tab = strchr(cp, '\t');
            if (tab) wild = atol(tab + 1);
            const char *nl = strchr(cp, '\n');
            cp = nl ? nl + 1 : cp + strlen(cp);
        }
        if (i == 0) exact0 = exact;

        if (exact == 0) {
            all_matched = 0;
            if (wild >= 0) {   /* pattern had no '%': partial-match probe applies */
                if (strlen(pat[i]) < 2) {
                    wo_printf(&body, "'%s' is too short. Symbols less than 2 characters are not indexed.", pat[i]);
                } else if (wild > 0) {
                    wo_printf(&body, "Retrying with partial matches for '*%s*':\n\n", pat[i]);
                    retry_idx = i;
                    break;     /* native goto retry_query: stop here, re-run */
                } else {
                    wo_printf(&body, "No partial matches found for '*%s*'.", pat[i]);
                }
            }
            wo_printf(&body, "\n");
        } else if (pat_count > 1) {
            wo_printf(&body, "Pattern '%s' matched %ld occurrences.\n", pat[i], exact);
        }
    }

    int show_verdict = 1;  /* cleared when a branch already reports the count */
    if (retry_idx < 0 && all_matched && pat_count > 0) {
        if (has_line_range) {
            wo_printf(&body, "No lines contain ALL patterns together.\n");
        } else if (has_filters) {
            /* Name the responsible filter so the user drops the right one,
             * instead of the blunt "0 matches" that sends them to grep. */
            diagnose_filter_exclusion_web(&body, build_info, pat, pat_count, exact0);
            show_verdict = 0;  /* the diagnostic already reports the count */
        }
    }

    /* The blunt verdict, last -- after the diagnostics that explain it.
     * Skipped when the filtered-miss branch already reported the count, and on
     * a partial-match retry (native's goto retry_query skips it; the pipeline
     * appends the retry's own results instead). */
    if (retry_idx < 0 && show_verdict) {
        wo_printf(&body, "0 matches\n");
    }

    wo_printf(&wo, "RETRY|%d\n", retry_idx);
    { char *b = wo_steal(&body); if (b) { wo_printf(&wo, "%s", b); free(b); } }
    { char *r = wo_steal(&wo); return r ? r : strdup("RETRY|-1\n"); }
}

/* Formats --files output: "Searching for:" header, one filepath per line,
 * "Found N files" footer.
 * build_info: the qi_web_build result (for the search/filter header).
 * rows_tsv: newline-separated rows of "directory\tfilename".
 * total_available: total distinct files (may exceed total_shown if limit hit). */
EMSCRIPTEN_KEEPALIVE
char *qi_web_format_files(const char *build_info, const char *rows_tsv,
                          int total_shown, int total_available) {
    WebOutput wo;
    if (wo_init(&wo) != 0) return strdup("Error: out of memory.");

    print_file_filter_warnings_web(&wo, build_info);
    print_alt_warning(&wo, build_info);
    /* Header: "Searching for:" + filter lines, matching native (main() prints
     * the same header before print_files_only -- no leading blank line, and
     * suppressed by -q; the file list and footer are not chrome). */
    if (!parse_flag(build_info, "QUIET")) {
        char patterns_buf[4096] = "";
        parse_patterns(build_info, patterns_buf, sizeof(patterns_buf));
        wo_printf(&wo, "Searching for: %s\n", patterns_buf);
        print_hdr_lines(&wo, build_info);
    }

    const char *p = rows_tsv ? rows_tsv : "";
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t row_len = nl ? (size_t)(nl - p) : strlen(p);
        if (row_len > 0) {
            const char *tab = memchr(p, '\t', row_len);
            if (tab) {
                size_t dir_len  = (size_t)(tab - p);
                size_t file_len = row_len - dir_len - 1;
                char dir[PATH_MAX_LENGTH]  = "";
                char file[PATH_MAX_LENGTH] = "";
                if (dir_len  < sizeof(dir))  { memcpy(dir,  p,       dir_len);  dir[dir_len]   = '\0'; }
                if (file_len < sizeof(file)) { memcpy(file, tab + 1, file_len); file[file_len] = '\0'; }
                char filepath[PATH_MAX_LENGTH];
                build_row_filepath(dir, file, filepath, sizeof(filepath));
                wo_printf(&wo, "%s\n", filepath);
            }
        }
        p = nl ? nl + 1 : p + row_len;
    }

    char file_word[16];
    if (total_available == 1) snprintf(file_word, sizeof(file_word), "file");
    else pluralize_common_word("file", file_word, sizeof(file_word));
    wo_printf(&wo, "\nFound %d %s", total_available, file_word);
    if (total_available > total_shown)
        wo_printf(&wo, " (showing first %d)", total_shown);
    wo_printf(&wo, "\n");

    { char *r = wo_steal(&wo); return r ? r : strdup("Error: out of memory."); }
}

EMSCRIPTEN_KEEPALIVE
void qi_web_free_result(char *ptr) {
    free(ptr);
}

EMSCRIPTEN_KEEPALIVE
char *qi_web_toc_format(const char *build_info, const char *rows_tsv,
                        int total_shown, int total_available,
                        const char *context_counts) {
    char *toc = format_toc_web(build_info, rows_tsv, total_shown,
                               total_available, context_counts);
    /* Native's alternation warning goes to stderr, so it shows even in TOC
     * mode (which -q otherwise leaves untouched); prepend it here. */
    if (!find_build_line(build_info, "ALT_WARN1")) return toc;
    WebOutput wo;
    if (wo_init(&wo) != 0) return toc;
    print_alt_warning(&wo, build_info);
    if (toc) {
        wo_printf(&wo, "%s", toc);
        free(toc);
    }
    { char *r = wo_steal(&wo); return r ? r : strdup("Error: out of memory."); }
}
