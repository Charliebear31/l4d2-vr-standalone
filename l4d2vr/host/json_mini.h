/* Small JSON reader for the SteamVR input files (action manifest, controller bindings). */
#pragma once
enum { JN_NULL, JN_BOOL, JN_NUM, JN_STR, JN_ARR, JN_OBJ };
typedef struct JNode JNode;
struct JNode {
    int type;
    char *key;          /* member name when inside an object */
    char *str;          /* JN_STR */
    double num;         /* JN_NUM, JN_BOOL */
    JNode *child, *next;
};
JNode *json_parse(const char *text);          /* 0 on a syntax error */
JNode *json_parse_file(const char *host_path);
void json_free(JNode *n);
JNode *json_get(const JNode *obj, const char *key);
const char *json_str(const JNode *obj, const char *key);   /* "" when missing */
