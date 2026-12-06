#include <string.h>

#include "extract/serializer.h"

static const ux_serializer sers[] = {
    {"md", "md", ux_ser_md},
    {"json", "json", ux_ser_json},
    {"html", "html", ux_ser_html},
    {"text", "txt", ux_ser_text},
    {NULL, NULL, NULL}};

const ux_serializer *ux_serializers(void) { return sers; }

const ux_serializer *ux_serializer_by_name(const char *name)
{
    const ux_serializer *s;
    for (s = sers; s->name; s++)
        if (strcmp(s->name, name) == 0) return s;
    return NULL;
}
