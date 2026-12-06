/* xdom.c - a read-only element tree over the XML pull parser */
#include <stdlib.h>
#include <string.h>

#include "xdom.h"
#include "extract/diag.h"

static int add_node(xdom *d)
{
    if (d->count == d->cap) {
        size_t nc = d->cap ? d->cap * 2 : 256;
        xd_node *nn = (xd_node *)realloc(d->n, nc * sizeof *nn);
        if (!nn) return -1;
        d->n = nn;
        d->cap = nc;
    }
    memset(&d->n[d->count], 0, sizeof d->n[0]);
    d->n[d->count].parent = d->n[d->count].child = d->n[d->count].last = d->n[d->count].next = -1;
    return (int)d->count++;
}

int xd_parse(xdom *d, const char *s, size_t n, size_t max_nodes)
{
    int ev, cur = 0, last_text = -1;
    memset(d, 0, sizeof *d);
    ux_buf_init(&d->text);
    ux_xml_init(&d->x, s, n, 256);
    if (max_nodes > 0x7fffffff) max_nodes = 0x7fffffff;
    if (add_node(d) < 0) { d->oom = 1; return UX_E_NOMEM; }
    while ((ev = ux_xml_next(&d->x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        if (ev == UX_XML_START) {
            int k;
            xd_node *p;
            if (d->count > max_nodes) { d->truncated = 1; break; }
            if ((k = add_node(d)) < 0) { d->oom = 1; return UX_E_NOMEM; }
            p = &d->n[k];
            p->name = d->x.name;
            p->nl = d->x.name_len;
            p->qname = d->x.qname;
            p->qnl = d->x.qname_len;
            p->attrs = d->x.attrs;
            p->al = d->x.attrs_len;
            p->parent = cur;
            if (d->n[cur].last >= 0) d->n[d->n[cur].last].next = k;
            else d->n[cur].child = k;
            d->n[cur].last = k;
            cur = k;
        } else if (ev == UX_XML_END) {
            if (cur > 0) cur = d->n[cur].parent;
        } else if (ev == UX_XML_TEXT && cur > 0) {
            xd_node *p = &d->n[cur];
            if (!p->tn) {
                p->text = d->text.n;
                last_text = cur;
            } else if (last_text != cur || p->text + p->tn != d->text.n) {
                continue; /* text after a child: not kept */
            }
            ux_buf_put(&d->text, d->x.text.p, d->x.text.n);
            if (d->text.oom) { d->oom = 1; return UX_E_NOMEM; }
            p->tn += d->x.text.n;
        }
    }
    return 0;
}

void xd_free(xdom *d)
{
    free(d->n);
    ux_buf_free(&d->text);
    ux_xml_free(&d->x);
    memset(d, 0, sizeof *d);
}

int xd_is(const xdom *d, int i, const char *local)
{
    size_t l;
    if (i <= 0 || (size_t)i >= d->count) return 0;
    l = strlen(local);
    return d->n[i].nl == l && !memcmp(d->n[i].name, local, l);
}

int xd_child(const xdom *d, int i, const char *local)
{
    int k;
    if (i < 0 || (size_t)i >= d->count) return -1;
    for (k = d->n[i].child; k >= 0; k = d->n[k].next)
        if (!local || xd_is(d, k, local)) return k;
    return -1;
}

int xd_next(const xdom *d, int i, const char *local)
{
    int k;
    if (i <= 0 || (size_t)i >= d->count) return -1;
    for (k = d->n[i].next; k >= 0; k = d->n[k].next)
        if (!local || xd_is(d, k, local)) return k;
    return -1;
}

int xd_path(const xdom *d, int i, const char *path)
{
    char step[64];
    while (i >= 0 && *path) {
        size_t l = strcspn(path, "/");
        int k;
        if (l >= sizeof step) return -1;
        memcpy(step, path, l);
        step[l] = '\0';
        for (k = d->n[i].child; k >= 0; k = d->n[k].next)
            if (xd_is(d, k, step)) break;
        i = k;
        path += l;
        if (*path == '/') path++;
    }
    return i;
}

int xd_walk(const xdom *d, int root, int i)
{
    if (d->n[i].child >= 0) return d->n[i].child;
    while (i != root && i > 0) {
        if (d->n[i].next >= 0) return d->n[i].next;
        i = d->n[i].parent;
    }
    return -1;
}

int xd_desc(const xdom *d, int i, const char *local)
{
    int k;
    if (i < 0 || (size_t)i >= d->count) return -1;
    for (k = xd_walk(d, i, i); k >= 0; k = xd_walk(d, i, k))
        if (xd_is(d, k, local)) return k;
    return -1;
}

static int attr_of(const xdom *d, int i, const char *local, ux_buf *out, int prefixed)
{
    ux_xml t;
    if (i <= 0 || (size_t)i >= d->count) return 0;
    memset(&t, 0, sizeof t);
    t.attrs = d->n[i].attrs;
    t.attrs_len = d->n[i].al;
    return prefixed == 2 ? ux_xml_qattr(&t, local, out) : prefixed ? ux_xml_pattr(&t, local, out) : ux_xml_attr(&t, local, out);
}

int xd_attr(const xdom *d, int i, const char *local, ux_buf *out) { return attr_of(d, i, local, out, 0); }
int xd_pattr(const xdom *d, int i, const char *local, ux_buf *out) { return attr_of(d, i, local, out, 1); }
int xd_qattr(const xdom *d, int i, const char *qname, ux_buf *out) { return attr_of(d, i, qname, out, 2); }

int xd_long(const xdom *d, int i, const char *local, ux_buf *tmp, long long *v)
{
    const char *s;
    long long r = 0;
    int neg = 0, digits = 0;
    if (!xd_attr(d, i, local, tmp) || !tmp->p) return 0;
    s = tmp->p;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s == '-' || *s == '+') neg = *s++ == '-';
    for (; *s >= '0' && *s <= '9'; s++, digits++) {
        if (r > 922337203685477580LL) return 0;
        r = r * 10 + (*s - '0');
    }
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (!digits || *s) return 0;
    *v = neg ? -r : r;
    return 1;
}

const char *xd_text(const xdom *d, int i, size_t *n)
{
    if (i <= 0 || (size_t)i >= d->count || !d->n[i].tn) { *n = 0; return ""; }
    *n = d->n[i].tn;
    return d->text.p + d->n[i].text;
}

size_t xd_prefix(const xdom *d, int i, const char **p)
{
    const xd_node *nd;
    if (i <= 0 || (size_t)i >= d->count) { *p = ""; return 0; }
    nd = &d->n[i];
    *p = nd->qname;
    return nd->qnl > nd->nl ? nd->qnl - nd->nl - 1 : 0;
}
