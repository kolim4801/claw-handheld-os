/*
 * claw-dolphin-controllers - assign connected pads to Dolphin's GameCube
 * ports before a game starts.
 *
 * C17 rewrite of claw-dolphin-controllers.py with the same CLI, output,
 * files and exit codes:
 *
 *   claw-dolphin-controllers [-h] [--dry-run]
 *
 * Pads are discovered with the SDL code of claw-eden-controllers.c (the
 * Python version imported claw-eden-controllers.py for this).  GCPadNew.ini
 * is regenerated and Dolphin.ini is rewritten through a faithful port of
 * Python's configparser (interpolation=None, case preserving keys), so the
 * files keep exactly the former formatting.
 *
 * Paths: $CLAW_HOME/.var/app/org.DolphinEmu.dolphin-emu/config/dolphin-emu,
 * CLAW_HOME defaulting to /home/claw.
 *
 * Build: gcc -O2 -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror \
 *            -o claw-dolphin-controllers claw-dolphin-controllers.c
 */
#ifndef CLAW_DOLPHIN_CONTROLLERS_C
#define CLAW_DOLPHIN_CONTROLLERS_C

#ifndef CLAW_EDEN_NO_MAIN
#define CLAW_EDEN_NO_MAIN
#endif
#include "claw-eden-controllers.c"

/* ======================================================================== */
/* configparser.ConfigParser(interpolation=None) with optionxform = str     */
/* ======================================================================== */

typedef struct {
    char *key, *value;
} claw_ini_opt;

typedef struct {
    char *name;
    claw_ini_opt *opts;
    size_t n;
} claw_ini_section;

typedef struct {
    claw_ini_section defaults; /* [DEFAULT] */
    claw_ini_section *sections;
    size_t n;
} claw_ini;

CLAW_FN claw_ini_section *claw_ini_find(claw_ini *ini, const char *name)
{
    for (size_t i = 0; i < ini->n; i++)
        if (!strcmp(ini->sections[i].name, name))
            return &ini->sections[i];
    return NULL;
}

CLAW_FN bool claw_ini_has_section(claw_ini *ini, const char *name) { return claw_ini_find(ini, name) != NULL; }

/* add_section() for a name that is neither DEFAULT nor present. */
CLAW_FN claw_ini_section *claw_ini_add_section(claw_ini *ini, const char *name)
{
    ini->sections = claw_xrealloc(ini->sections, (ini->n + 1) * sizeof *ini->sections);
    ini->sections[ini->n] = (claw_ini_section){claw_strdup(name), NULL, 0};
    return &ini->sections[ini->n++];
}

CLAW_FN claw_ini_opt *claw_ini_section_get(claw_ini_section *s, const char *key)
{
    for (size_t i = 0; i < s->n; i++)
        if (!strcmp(s->opts[i].key, key))
            return &s->opts[i];
    return NULL;
}

/* sectdict[key] = value: existing keys keep their position. */
CLAW_FN claw_ini_opt *claw_ini_section_set(claw_ini_section *s, const char *key, const char *value)
{
    claw_ini_opt *o = claw_ini_section_get(s, key);
    if (o) {
        free(o->value);
        o->value = claw_strdup(value);
        return o;
    }
    s->opts = claw_xrealloc(s->opts, (s->n + 1) * sizeof *s->opts);
    s->opts[s->n] = (claw_ini_opt){claw_strdup(key), claw_strdup(value)};
    return &s->opts[s->n++];
}

/* ConfigParser.set() / section proxy assignment on an existing section. */
CLAW_FN void claw_ini_set(claw_ini *ini, const char *section, const char *key, const char *value)
{
    claw_ini_section *s = strcmp(section, "DEFAULT") ? claw_ini_find(ini, section) : &ini->defaults;
    if (s)
        claw_ini_section_set(s, key, value);
}

CLAW_FN void claw_ini_free_section(claw_ini_section *s)
{
    for (size_t i = 0; i < s->n; i++) {
        free(s->opts[i].key);
        free(s->opts[i].value);
    }
    free(s->opts);
    free(s->name);
}

CLAW_FN void claw_ini_free(claw_ini *ini)
{
    claw_ini_free_section(&ini->defaults);
    for (size_t i = 0; i < ini->n; i++)
        claw_ini_free_section(&ini->sections[i]);
    free(ini->sections);
    memset(ini, 0, sizeof *ini);
}

/* SECTCRE: \[(?P<header>.+)\] matched at the start of the clean line. */
CLAW_FN bool claw_ini_header(const char *clean, size_t n, size_t *hlen)
{
    if (n < 3 || clean[0] != '[')
        return false;
    for (size_t j = n; j-- > 2;)
        if (clean[j] == ']') {
            *hlen = j - 1;
            return true;
        }
    return false;
}

typedef struct {
    char **items;
    size_t n;
} claw_strset;

CLAW_FN bool claw_strset_has(const claw_strset *s, const char *v)
{
    for (size_t i = 0; i < s->n; i++)
        if (!strcmp(s->items[i], v))
            return true;
    return false;
}

CLAW_FN void claw_strset_add(claw_strset *s, char *owned)
{
    if (claw_strset_has(s, owned)) {
        free(owned);
        return;
    }
    s->items = claw_xrealloc(s->items, (s->n + 1) * sizeof *s->items);
    s->items[s->n++] = owned;
}

CLAW_FN void claw_strset_free(claw_strset *s)
{
    for (size_t i = 0; i < s->n; i++)
        free(s->items[i]);
    free(s->items);
}

CLAW_FN void claw_ini_source(claw_buf *b, const char *path)
{
    claw_buf_puts(b, "PosixPath(");
    claw_repr(b, path);
    claw_buf_putc(b, ')');
}

/* RawConfigParser._read() over text that is valid UTF-8 with universal
 * newlines already applied. */
CLAW_FN int claw_ini_parse(claw_ini *ini, const char *text, size_t textlen, const char *path)
{
    claw_strset added = {0};
    claw_buf errors = {0};
    claw_ini_section *cursect = NULL;
    char *sectname = NULL, *optname = NULL; /* optname NULL means None */
    size_t lineno = 0, indent_level = 0;
    int rc = -1;
    size_t pos = 0;
    while (pos < textlen) {
        size_t start = pos;
        const char *nl = memchr(text + pos, '\n', textlen - pos);
        pos = nl ? (size_t)(nl - text) + 1 : textlen;
        const char *line = text + start;
        size_t len = pos - start;
        lineno++;
        size_t a, z;
        claw_py_strip_span(line, len, &a, &z);
        bool comment = z > a && (line[a] == '#' || line[a] == ';');
        const char *clean = line + a;
        size_t cleanlen = comment ? 0 : z - a;
        if (!cleanlen) {
            if (!comment && cursect && optname && *optname) {
                claw_ini_opt *o = claw_ini_section_get(cursect, optname);
                if (o) {
                    char *v = claw_sprintf("%s\n", o->value);
                    free(o->value);
                    o->value = v;
                }
            }
            continue;
        }
        size_t cur_indent = 0;
        for (size_t k = 0; k < a;) {
            uint32_t cp;
            k += claw_utf8_cp(line + k, a - k, &cp);
            cur_indent++;
        }
        if (cursect && optname && *optname && cur_indent > indent_level) {
            claw_ini_opt *o = claw_ini_section_get(cursect, optname);
            if (o) {
                char *v = claw_sprintf("%s\n%.*s", o->value, (int)cleanlen, clean);
                free(o->value);
                o->value = v;
            }
            continue;
        }
        indent_level = cur_indent;
        size_t hlen;
        bool header = claw_ini_header(clean, cleanlen, &hlen);
        if (!header && !cursect) {
            claw_buf b = {0};
            claw_buf_puts(&b, "File contains no section headers.\nfile: ");
            claw_ini_source(&b, path);
            claw_buf_printf(&b, ", line: %zu\n", lineno);
            claw_repr_n(&b, line, len);
            claw_raise(CLAW_E_OTHER, "configparser.MissingSectionHeaderError", "%s", b.data);
            claw_buf_free(&b);
            goto out;
        }
        if (header) {
            free(sectname);
            sectname = claw_strndup(clean + 1, hlen);
            claw_ini_section *existing = claw_ini_find(ini, sectname);
            if (existing) {
                char *tag = claw_sprintf("S%s", sectname);
                if (claw_strset_has(&added, tag)) {
                    free(tag);
                    claw_buf b = {0};
                    claw_buf_puts(&b, "While reading from ");
                    claw_ini_source(&b, path);
                    claw_buf_printf(&b, " [line %2zu]: section ", lineno);
                    claw_repr(&b, sectname);
                    claw_buf_puts(&b, " already exists");
                    claw_raise(CLAW_E_OTHER, "configparser.DuplicateSectionError", "%s", b.data);
                    claw_buf_free(&b);
                    goto out;
                }
                cursect = existing;
                claw_strset_add(&added, tag);
            } else if (!strcmp(sectname, "DEFAULT")) {
                cursect = &ini->defaults;
            } else {
                cursect = claw_ini_add_section(ini, sectname);
                claw_strset_add(&added, claw_sprintf("S%s", sectname));
            }
            free(optname);
            optname = NULL;
            continue;
        }
        size_t p = 0;
        while (p < cleanlen && clean[p] != '=' && clean[p] != ':')
            p++;
        if (p == cleanlen) {
            claw_buf_printf(&errors, "\n\t[line %2zu]: ", lineno);
            claw_repr_n(&errors, line, len);
            continue;
        }
        size_t oa, oz, va, vz;
        claw_py_strip_span(clean, p, &oa, &oz);
        claw_py_strip_span(clean + p + 1, cleanlen - p - 1, &va, &vz);
        if (oz == 0) {
            claw_buf_printf(&errors, "\n\t[line %2zu]: ", lineno);
            claw_repr_n(&errors, line, len);
        }
        free(optname);
        optname = claw_strndup(clean, oz);
        char *tag = claw_sprintf("O%s%c%s", sectname, 1, optname);
        if (claw_strset_has(&added, tag)) {
            free(tag);
            claw_buf b = {0};
            claw_buf_puts(&b, "While reading from ");
            claw_ini_source(&b, path);
            claw_buf_printf(&b, " [line %2zu]: option ", lineno);
            claw_repr(&b, optname);
            claw_buf_puts(&b, " in section ");
            claw_repr(&b, sectname);
            claw_buf_puts(&b, " already exists");
            claw_raise(CLAW_E_OTHER, "configparser.DuplicateOptionError", "%s", b.data);
            claw_buf_free(&b);
            goto out;
        }
        claw_strset_add(&added, tag);
        char *value = claw_strndup(clean + p + 1 + va, vz - va);
        claw_ini_section_set(cursect, optname, value);
        free(value);
    }
    if (errors.len) {
        claw_buf b = {0};
        claw_buf_puts(&b, "Source contains parsing errors: ");
        claw_ini_source(&b, path);
        claw_buf_add(&b, errors.data, errors.len);
        claw_raise(CLAW_E_OTHER, "configparser.ParsingError", "%s", b.data);
        claw_buf_free(&b);
        goto out;
    }
    rc = 0;
out:
    /* _join_multiline_values(): '\n'.join(lines).rstrip() for every value
     * of this freshly read parser. */
    for (size_t k = 0; k <= ini->n; k++) {
        claw_ini_section *sect = k < ini->n ? &ini->sections[k] : &ini->defaults;
        for (size_t i = 0; i < sect->n; i++) {
            char *v = sect->opts[i].value;
            size_t e = strlen(v);
            while (e > 0) {
                size_t q = claw_utf8_prev(v, e);
                uint32_t cp;
                claw_utf8_cp(v + q, e - q, &cp);
                if (!claw_py_isspace(cp))
                    break;
                e = q;
            }
            v[e] = '\0';
        }
    }
    free(sectname);
    free(optname);
    claw_strset_free(&added);
    claw_buf_free(&errors);
    return rc;
}

/* ConfigParser.read(path): unreadable files are skipped silently. */
CLAW_FN int claw_ini_read(claw_ini *ini, const char *path)
{
    char *data;
    size_t n;
    if (claw_read_bytes(path, &data, &n)) {
        if (claw_err.kind == CLAW_E_OS)
            return 0;
        return -1;
    }
    if (claw_utf8_check(data, n)) {
        free(data);
        return -1;
    }
    n = claw_translate_newlines(data, n);
    int rc = claw_ini_parse(ini, data, n, path);
    free(data);
    return rc;
}

CLAW_FN int claw_ini_write_section(const claw_ini_section *s, const char *name, claw_buf *out)
{
    claw_buf_printf(out, "[%s]\n", name);
    for (size_t i = 0; i < s->n; i++) {
        const char *key = s->opts[i].key;
        size_t hl;
        const char *bad = NULL;
        if (claw_ini_header(key, strlen(key), &hl))
            return claw_raise(CLAW_E_OTHER, "configparser.InvalidWriteError",
                              "Cannot write key %s; begins with section pattern", key);
        if (strchr(key, '='))
            bad = "=";
        else if (strchr(key, ':'))
            bad = ":";
        if (bad)
            return claw_raise(CLAW_E_OTHER, "configparser.InvalidWriteError",
                              "Cannot write key %s; contains delimiter %s", key, bad);
        claw_buf_printf(out, "%s = ", key);
        for (const char *v = s->opts[i].value; *v; v++) {
            if (*v == '\r') {
                if (v[1] == '\n')
                    v++;
                claw_buf_puts(out, "\n\t");
            } else if (*v == '\n') {
                claw_buf_puts(out, "\n\t");
            } else {
                claw_buf_putc(out, *v);
            }
        }
        claw_buf_putc(out, '\n');
    }
    claw_buf_putc(out, '\n');
    return 0;
}

/* RawConfigParser.write(fp) */
CLAW_FN int claw_ini_write(const claw_ini *ini, claw_buf *out)
{
    if (ini->defaults.n && claw_ini_write_section(&ini->defaults, "DEFAULT", out))
        return -1;
    for (size_t i = 0; i < ini->n; i++)
        if (claw_ini_write_section(&ini->sections[i], ini->sections[i].name, out))
            return -1;
    return 0;
}

/* ======================================================================== */
/* Dolphin controller assignment                                            */
/* ======================================================================== */

typedef struct {
    const eden_pad *pad;
    int index;
} dolphin_slot;

/* discover(): SDL pads numbered per name, integrated controller first. */
CLAW_FN int dolphin_discover(eden_pads *pads, dolphin_slot *slots, size_t *count)
{
    if (eden_discover_pads(pads))
        return -1;
    dolphin_slot *numbered = claw_xmalloc((pads->n + 1) * sizeof *numbered);
    for (size_t i = 0; i < pads->n; i++) {
        numbered[i].pad = &pads->items[i];
        numbered[i].index = 0;
        for (size_t k = 0; k < i; k++)
            if (!strcmp(pads->items[k].name, pads->items[i].name))
                numbered[i].index++;
    }
    size_t o = 0;
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < pads->n; i++)
            if (eden_is_claw(numbered[i].pad) == (pass == 0) && o < 4)
                slots[o++] = numbered[i];
    free(numbered);
    *count = o;
    return 0;
}

CLAW_FN void dolphin_pad_config(claw_buf *b, const eden_pad *pad, int index)
{
    bool nintendo = pad->vendor == 0x057E || strstr(pad->name, "Nintendo") || strstr(pad->name, "Pro Controller");
    static const char *const faces[2][4] = {
        {"Button S", "Button E", "Button W", "Button N"},
        {"Button E", "Button S", "Button N", "Button W"},
    };
    static const char letters[] = "ABXY";
    claw_buf_printf(b, "Device = SDL/%d/%s\n", index, pad->name);
    for (int i = 0; i < 4; i++)
        claw_buf_printf(b, "Buttons/%c = `%s`\n", letters[i], faces[nintendo][i]);
    claw_buf_puts(b, "Buttons/Z = `Shoulder R`\n"
                     "Buttons/Start = Start\n"
                     "Main Stick/Up = `Left Y+`\n"
                     "Main Stick/Down = `Left Y-`\n"
                     "Main Stick/Left = `Left X-`\n"
                     "Main Stick/Right = `Left X+`\n"
                     "Main Stick/Dead Zone = 12.00\n"
                     "C-Stick/Up = `Right Y+`\n"
                     "C-Stick/Down = `Right Y-`\n"
                     "C-Stick/Left = `Right X-`\n"
                     "C-Stick/Right = `Right X+`\n"
                     "C-Stick/Dead Zone = 12.00\n"
                     "Triggers/L = `Trigger L`\n"
                     "Triggers/R = `Trigger R`\n"
                     "Triggers/L-Analog = `Trigger L`\n"
                     "Triggers/R-Analog = `Trigger R`\n"
                     "D-Pad/Up = `Pad N`\n"
                     "D-Pad/Down = `Pad S`\n"
                     "D-Pad/Left = `Pad W`\n"
                     "D-Pad/Right = `Pad E`\n"
                     "Rumble/Motor = Motor\n");
}

/* atomic_write(): parents, a 0600 NamedTemporaryFile, fsync, os.replace. */
CLAW_FN int dolphin_atomic_write(const char *path, const char *data, size_t n)
{
    char *parent = claw_path_parent(path);
    char *tmp = NULL;
    int rc = -1;
    if (claw_mkdir(parent, true, true) || claw_write_named_temp(parent, data, n, &tmp))
        goto out;
    if (claw_replace(tmp, path)) {
        unlink(tmp);
        goto out;
    }
    rc = 0;
out:
    free(parent);
    free(tmp);
    return rc;
}

CLAW_FN void dolphin_names(claw_buf *b, const char *label, const dolphin_slot *slots, size_t n)
{
    claw_buf_printf(b, "%s ", label);
    for (size_t i = 0; i < n; i++)
        claw_buf_printf(b, "%s%s -> P%zu", i ? ", " : "", slots[i].pad->name, i + 1);
    claw_buf_putc(b, '\n');
}

CLAW_FN int dolphin_main(bool dry_run)
{
    eden_pads pads = {0};
    dolphin_slot slots[4];
    size_t n = 0;
    if (dolphin_discover(&pads, slots, &n))
        return -1;
    if (!n || !eden_is_claw(slots[0].pad)) {
        eden_pads_free(&pads);
        return claw_system_exit_msg("Integrated Claw controller missing; preserving current Dolphin mapping");
    }
    int rc = -1;
    claw_buf gcpad = {0}, dolphin = {0}, out = {0};
    claw_ini ini = {0};
    char *config = claw_home_path(".var/app/org.DolphinEmu.dolphin-emu/config/dolphin-emu");
    char *dolphin_file = claw_path_join(config, "Dolphin.ini");
    char *gcpad_file = claw_path_join(config, "GCPadNew.ini");
    for (size_t slot = 0; slot < 4; slot++) {
        claw_buf_printf(&gcpad, "[GCPad%zu]\n", slot + 1);
        if (slot < n)
            dolphin_pad_config(&gcpad, slots[slot].pad, slots[slot].index);
        if (slot < 3)
            claw_buf_putc(&gcpad, '\n');
    }
    if (claw_ini_read(&ini, dolphin_file))
        goto done;
    if (!claw_ini_has_section(&ini, "Core"))
        claw_ini_add_section(&ini, "Core");
    for (size_t slot = 0; slot < 4; slot++) {
        char key[32];
        snprintf(key, sizeof key, "SIDevice%zu", slot);
        claw_ini_set(&ini, "Core", key, slot < n ? "6" : "0");
    }
    if (claw_ini_write(&ini, &dolphin))
        goto done;
    if (dry_run) {
        dolphin_names(&out, "Connected:", slots, n);
        claw_buf_add(&out, gcpad.data, gcpad.len);
        claw_buf_puts(&out, "\nPorts: ");
        for (size_t i = 0; i < 4; i++)
            claw_buf_printf(&out, "%s%zu=%s", i ? ", " : "", i + 1, i < n ? "active" : "off");
        claw_buf_putc(&out, '\n');
        rc = claw_print(out.data, out.len, false);
        goto done;
    }
    if (dolphin_atomic_write(gcpad_file, gcpad.data, gcpad.len) ||
        dolphin_atomic_write(dolphin_file, dolphin.data ? dolphin.data : "", dolphin.len))
        goto done;
    dolphin_names(&out, "Assigned:", slots, n);
    rc = claw_print(out.data, out.len, false);
done:
    claw_buf_free(&gcpad);
    claw_buf_free(&dolphin);
    claw_buf_free(&out);
    claw_ini_free(&ini);
    free(config);
    free(dolphin_file);
    free(gcpad_file);
    eden_pads_free(&pads);
    return rc;
}

#ifndef CLAW_DOLPHIN_NO_MAIN
int main(int argc, char **argv)
{
    claw_runtime_init();
    claw_ap_opt opts[] = {
        {{"-h", "--help"}, CLAW_AP_HELP, false, NULL, NULL},
        {{"--dry-run", NULL}, CLAW_AP_FLAG, false, NULL, NULL},
    };
    claw_ap ap = {
        .prog = claw_prog_name(argv[0]),
        .opts = opts,
        .nopts = 2,
    };
    claw_ap_parse(&ap, argc, argv);
    return claw_exit_status(dolphin_main(opts[1].flag) ? claw_report_error() : 0);
}
#endif

#endif /* CLAW_DOLPHIN_CONTROLLERS_C */
