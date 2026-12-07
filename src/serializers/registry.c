#include <string.h>

#include "extract/serializer.h"

static const ux_serializer sers[] = {
    {"md", "md", ux_ser_md},
    {"json", "json", ux_ser_json},
    {"yaml", "yaml", ux_ser_yaml},
    {"html", "html", ux_ser_html},
    {"text", "txt", ux_ser_text},
    {"doctags", "doctags", ux_ser_doctags},
#ifndef EXTRACT_NO_GGUF
    {"chunks", "jsonl", ux_ser_chunks},
#endif
    {NULL, NULL, NULL}};

const ux_serializer *ux_serializers(void) { return sers; }

const ux_serializer *ux_serializer_by_name(const char *name)
{
    const ux_serializer *s;
    for (s = sers; s->name; s++)
        if (strcmp(s->name, name) == 0) return s;
    return NULL;
}
