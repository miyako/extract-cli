/* Keep YAML and JSON schemas in lockstep; only the tested writer differs. */
#include "extract/yamlw.h"

#define EXTRACT_JSONW_H
#define ux_jw ux_yw
#define ux_jw_init ux_yw_init
#define ux_jw_obj ux_yw_obj
#define ux_jw_obj_end ux_yw_obj_end
#define ux_jw_arr ux_yw_arr
#define ux_jw_arr_end ux_yw_arr_end
#define ux_jw_key ux_yw_key
#define ux_jw_str ux_yw_str
#define ux_jw_cstr ux_yw_cstr
#define ux_jw_int ux_yw_int
#define ux_jw_uint ux_yw_uint
#define ux_jw_bool ux_yw_bool
#define ux_jw_raw ux_yw_raw
#define ux_jw_null ux_yw_null
#define ux_jw_ref ux_yw_ref
#define ux_ser_json ux_ser_yaml
#include "json.c"
