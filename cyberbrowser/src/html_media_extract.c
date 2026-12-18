#include "cyber_env.h"
#include "encoding_std.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <stdint.h>
#include <stdarg.h>
#include "css_charset.h"
#include "html_media_extract.h"
#include "dom_fetch.h"
#include "html_dom.h"
#include "dom_store.h"
#include "dom_js.h"
#include "dom_wrap.h"
#include "dom_parse.h"
#include "http_download.h"
#include "js_quickjs.h"
#include "platform.h"
#include "url_utils.h"
#include "cyber_profile.h"
#include "css_layout.h"
#include "url_whatwg.h"
#include "import_map.h"
#include "page_engine.h"
extern void dom_doc_set(JSContextHandle ctx, GCValue doc, const char *k, GCValue v);

extern const char *g_cyber_start_url;

/* Return the origin (scheme://host) of g_cyber_start_url, falling back to
 * https://localhost when no start URL is available. */
static const char *cyber_get_origin_base(void) {
    static char origin[1024] = {0};
    static int initialized = 0;
    if (!initialized) {
        const char *start = g_cyber_start_url && g_cyber_start_url[0] ? g_cyber_start_url : "https://localhost/";
        const char *scheme_end = strstr(start, "://");
        const char *path_start = scheme_end ? strchr(scheme_end + 3, '/') : NULL;
        size_t len = path_start ? (size_t)(path_start - start) : strlen(start);
        if (len >= sizeof(origin)) len = sizeof(origin) - 1;
        memcpy(origin, start, len);
        origin[len] = '\0';
        if (len == 0) {
            strncpy(origin, "https://localhost", sizeof(origin) - 1);
            origin[sizeof(origin) - 1] = '\0';
        }
        initialized = 1;
    }
    return origin;
}

/* Logging wrapper that uses platform abstraction */
static void log_to_file(const char *tag, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    platform_vlog(LOG_LEVEL_INFO, tag, fmt, args);
    va_end(args);
}

// HTML Entity decoding helper - converts HTML entities to actual characters
// Handles: &lt; &gt; &amp; &quot; &apos; &#123; (decimal) &#x7B; (hex)
static int decode_html_entity(const char *input, char *output, size_t output_len) {
    if (!input || !output || output_len == 0) return 0;
    
    const char *p = input;
    char *out = output;
    size_t remaining = output_len - 1;  // Reserve space for null terminator
    
    while (*p && remaining > 0) {
        if (*p == '&') {
            const char *end = strchr(p, ';');
            if (end && end - p < 20) {  // Reasonable entity length
                size_t entity_len = end - p - 1;  // Length without '&' and ';'
                const char *entity = p + 1;
                char decoded = 0;
                int valid_entity = 0;
                
                // Named entities
                if (strncmp(entity, "lt", entity_len) == 0 && entity_len == 2) {
                    decoded = '<';
                    valid_entity = 1;
                } else if (strncmp(entity, "gt", entity_len) == 0 && entity_len == 2) {
                    decoded = '>';
                    valid_entity = 1;
                } else if (strncmp(entity, "amp", entity_len) == 0 && entity_len == 3) {
                    decoded = '&';
                    valid_entity = 1;
                } else if (strncmp(entity, "quot", entity_len) == 0 && entity_len == 4) {
                    decoded = '"';
                    valid_entity = 1;
                } else if (strncmp(entity, "apos", entity_len) == 0 && entity_len == 4) {
                    decoded = '\'';
                    valid_entity = 1;
                } else if (strncmp(entity, "nbsp", entity_len) == 0 && entity_len == 4) {
                    decoded = ' ';
                    valid_entity = 1;
                }
                // Numeric entities: &#123; (decimal)
                else if (*entity == '#' && entity_len > 1) {
                    const char *num_start = entity + 1;
                    if (*num_start == 'x' || *num_start == 'X') {
                        // Hex entity: &#x3b; or &#x7B;
                        long val = strtol(num_start + 1, NULL, 16);
                        if (val > 0 && val <= 0xFF) {
                            decoded = (char)val;
                            valid_entity = 1;
                        }
                    } else {
                        // Decimal entity: &#59;
                        long val = strtol(num_start, NULL, 10);
                        if (val > 0 && val <= 0xFF) {
                            decoded = (char)val;
                            valid_entity = 1;
                        }
                    }
                }
                
                if (valid_entity) {
                    *out++ = decoded;
                    remaining--;
                    p = end + 1;  // Skip past the entity
                    continue;
                }
            }
        }
        
        // Not an entity or entity too long, copy as-is
        *out++ = *p++;
        remaining--;
    }
    
    *out = '\0';
    return (int)(out - output);
}

// Decode hex-escaped content (\x3b -> ;)
// Handles \xNN format escape sequences commonly found in obfuscated JSON
static int decode_hex_escapes(const char *input, char *output, size_t output_len) {
    if (!input || !output || output_len == 0) return 0;
    
    const char *p = input;
    char *out = output;
    size_t remaining = output_len - 1;
    
    while (*p && remaining > 0) {
        // Check for \xNN pattern (hex escape sequence)
        if (*p == '\\' && *(p + 1) == 'x' && 
            isxdigit((unsigned char)*(p + 2)) && 
            isxdigit((unsigned char)*(p + 3))) {
            // Decode hex value
            int val1 = tolower((unsigned char)*(p + 2));
            int val2 = tolower((unsigned char)*(p + 3));
            int hex_val = ((val1 >= 'a' ? val1 - 'a' + 10 : val1 - '0') << 4) |
                          (val2 >= 'a' ? val2 - 'a' + 10 : val2 - '0');
            
            // Accept any valid byte value (0x00-0xFF) that's not null
            // This includes all printable ASCII, common symbols like = ; & %, etc.
            if (hex_val != 0) {
                *out++ = (char)hex_val;
                remaining--;
                p += 4;  // Skip entire \xNN sequence
                continue;
            }
        }
        
        // Regular character copy
        *out++ = *p++;
        remaining--;
    }
    
    *out = '\0';
    return (int)(out - output);
}

// Full HTML unescape - combines entity and hex decoding
static char* html_unescape(const char *input, size_t input_len) {
    if (!input || input_len == 0) return NULL;
    
    // Allocate output buffer (same size as input, will be smaller or equal)
    char *output = (char*)malloc(input_len + 1);
    if (!output) return NULL;
    
    // First pass: decode HTML entities
    char *temp = (char*)malloc(input_len + 1);
    if (!temp) {
        free(output);
        return NULL;
    }
    
    decode_html_entity(input, temp, input_len + 1);
    
    // Second pass: decode hex escapes
    decode_hex_escapes(temp, output, input_len + 1);
    
    free(temp);
    return output;
}

// UTF-8 validation and repair
// Fixes common UTF-8 encoding issues like truncated sequences or invalid bytes
static char* repair_utf8(const char *input, size_t input_len) {
    if (!input || input_len == 0) return NULL;
    
    char *output = (char*)malloc(input_len + 1);
    if (!output) return NULL;
    
    const uint8_t *p = (const uint8_t *)input;
    char *out = output;
    size_t remaining = input_len;
    
    while (remaining > 0) {
        uint8_t c = *p;
        
        // Single-byte ASCII (0x00-0x7F)
        if ((c & 0x80) == 0) {
            *out++ = c;
            p++;
            remaining--;
        }
        // Two-byte sequence (0xC2-0xDF, 0x80-0xBF)
        else if ((c & 0xE0) == 0xC0) {
            if (remaining >= 2 && (p[1] & 0xC0) == 0x80) {
                // Valid 2-byte sequence
                *out++ = c;
                *out++ = p[1];
                p += 2;
                remaining -= 2;
            } else {
                // Truncated or invalid, skip
                p++;
                remaining--;
            }
        }
        // Three-byte sequence (0xE0-0xEF, 0x80-0xBF, 0x80-0xBF)
        else if ((c & 0xF0) == 0xE0) {
            if (remaining >= 3 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
                // Valid 3-byte sequence
                *out++ = c;
                *out++ = p[1];
                *out++ = p[2];
                p += 3;
                remaining -= 3;
            } else {
                // Truncated or invalid, skip
                p++;
                remaining--;
            }
        }
        // Four-byte sequence (0xF0-0xF4, 0x80-0xBF, 0x80-0xBF, 0x80-0xBF)
        else if ((c & 0xF8) == 0xF0) {
            if (remaining >= 4 && (p[1] & 0xC0) == 0x80 && 
                (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
                // Valid 4-byte sequence
                *out++ = c;
                *out++ = p[1];
                *out++ = p[2];
                *out++ = p[3];
                p += 4;
                remaining -= 4;
            } else {
                // Truncated or invalid, skip
                p++;
                remaining--;
            }
        }
        // Invalid byte (continuation byte without start, or invalid start byte)
        else {
            // Skip invalid byte
            p++;
            remaining--;
        }
    }
    
    *out = '\0';
    return output;
}

// Clean and decode extracted JSON content
// Handles all three issues: HTML entities, hex escapes, and UTF-8 issues
static char* clean_json_content(const char *input, size_t input_len) {
    if (!input || input_len == 0) return NULL;
    
    // Step 1: Decode HTML entities and hex escapes
    char *decoded = html_unescape(input, input_len);
    if (!decoded) return NULL;
    
    // Step 2: Repair UTF-8 sequences
    size_t decoded_len = strlen(decoded);
    char *repaired = repair_utf8(decoded, decoded_len);
    free(decoded);
    
    return repaired;
}

#define LOG_TAG "html_extract"
#define LOG_INFO(...) platform_log(LOG_LEVEL_INFO, LOG_TAG, __VA_ARGS__)
#define LOG_ERROR(...) platform_log(LOG_LEVEL_ERROR, LOG_TAG, __VA_ARGS__)
#define LOG_WARN(...) platform_log(LOG_LEVEL_WARN, LOG_TAG, __VA_ARGS__)

#define MAX_SCRIPT_URLS 32
/* (a script's URL up to this: Gemini's main bundle, 581 characters, was skipped without a word at 512,
 * and the page never started) */
#define SCRIPT_URL_MAX_LEN 4096
#define MAX_SCRIPTS 64  // Total scripts (external + inline)
#define MAX_HTML_SIZE (20 * 1024 * 1024)  // 20MB max for large pages with big JSON payloads

// Script types
typedef enum {
    SCRIPT_TYPE_EXTERNAL,
    SCRIPT_TYPE_INLINE,
    SCRIPT_TYPE_JSON_LD    // application/ld+json structured data
} ScriptType;

// Script info with parse order tracking
typedef struct {
    int parse_order;           // Order in which script appears in HTML (0 = first)
    ScriptType type;           // External, inline, or JSON-LD
    char mime_type[64];        // MIME type from type attribute (e.g., "application/ld+json")
    char url[SCRIPT_URL_MAX_LEN];  // For external scripts: URL to fetch
    char *content;             // For inline scripts: content; for external: fetched content
    size_t content_len;        // Length of content
} ScriptInfo;


static char *url_normalize(const char *base, const char *rel, char *out, size_t out_len) {
    if (!rel || !out || out_len == 0) return NULL;
    
    // Already absolute (including data:, blob:, javascript:, etc.)
    if (url_has_scheme(rel)) {
        strncpy(out, rel, out_len - 1);
        out[out_len - 1] = '\0';
        return out;
    }
    
    // Protocol-relative
    if (strncmp(rel, "//", 2) == 0) {
        snprintf(out, out_len, "https:%s", rel);
        return out;
    }
    
    // Relative to base
    if (base) {
        const char *base_end = base;
        const char *last_slash = strrchr(base, '/');
        if (last_slash) {
            size_t base_len = last_slash - base + 1;
            snprintf(out, out_len, "%.*s%s", (int)base_len, base, rel);
        } else {
            snprintf(out, out_len, "%s/%s", base, rel);
        }
        return out;
    }
    
    strncpy(out, rel, out_len - 1);
    out[out_len - 1] = '\0';
    return out;
}

// URL decode helper



static bool script_tag_name_at(const char *p, const char *name, size_t n) {
    /* 'name' (lower case) followed by whitespace, '/' or '>' */
    if (strncasecmp(p, name, n) != 0) return false;
    char c = p[n];
    return c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ' || c == '/' || c == '>';
}

// Find the end of a <script> element's text, per the HTML tokenizer's
// script data states (https://html.spec.whatwg.org/#script-data-state):
// the text ends at the first "</script" followed by whitespace, '/' or '>',
// except inside "<!-- ... <script> ... </script>" (the double-escaped
// state).  JavaScript strings and comments are NOT special: a browser ends
// the script at "</script>" even inside a JS string.  Returns a pointer to
// the '<' of the end tag, or NULL.
static const char* find_script_end(const char *content_start) {
    if (!content_start) return NULL;
    enum { SD_DATA, SD_ESCAPED, SD_DOUBLE_ESCAPED } st = SD_DATA;
    const char *p = content_start;
    while ((p = strpbrk(p, "<-")) != NULL) {
        if (*p == '-') {
            if (st != SD_DATA && p[1] == '-' && p[2] == '>') {
                st = SD_DATA;
                p += 3;
            } else {
                p++;
            }
            continue;
        }
        /* *p == '<' */
        if (p[1] == '/' && script_tag_name_at(p + 2, "script", 6)) {
            if (st != SD_DOUBLE_ESCAPED) return p;
            st = SD_ESCAPED;
            p += 8;
        } else if (st == SD_DATA && p[1] == '!' && p[2] == '-' && p[3] == '-') {
            st = SD_ESCAPED;
            p += 2;    /* leave "--" so "<!-->" sees its "-->" */
        } else if (st == SD_ESCAPED && script_tag_name_at(p + 1, "script", 6)) {
            st = SD_DOUBLE_ESCAPED;
            p += 7;
        } else {
            p++;
        }
    }
    return NULL;  // No closing tag found
}

// Position just past the '>' of the end tag found by find_script_end().
static const char* script_close_end(const char *end_tag) {
    const char *gt = strchr(end_tag, '>');
    return gt ? gt + 1 : end_tag + strlen(end_tag);
}

// Extract inline scripts from HTML (scripts without src attribute)
// These contain initialization code for page config/data payloads.
int html_extract_inline_scripts(const char *html, char **out_scripts, int max_scripts) {
    if (!html || !out_scripts || max_scripts <= 0) return 0;
    
    int count = 0;
    const char *p = html;
    
    while ((p = strstr(p, "<script")) != NULL && count < max_scripts) {
        // Find end of opening tag properly (handling quotes)
        const char *tag_start = p;
        const char *tag_end = tag_start + 7; // Skip "<script"
        bool in_quote = false;
        char quote_char = 0;
        
        while (*tag_end) {
            if (!in_quote) {
                if (*tag_end == '"' || *tag_end == '\'') {
                    in_quote = true;
                    quote_char = *tag_end;
                } else if (*tag_end == '>') {
                    break;
                }
            } else {
                if (*tag_end == quote_char) {
                    in_quote = false;
                }
            }
            tag_end++;
        }
        
        if (*tag_end != '>') break; // No closing bracket found
        
        // Check for src= in the tag (must be outside quotes)
        bool has_src = false;
        const char *check = tag_start;
        in_quote = false;
        quote_char = 0;
        
        while (check < tag_end) {
            if (!in_quote) {
                if (*check == '"' || *check == '\'') {
                    in_quote = true;
                    quote_char = *check;
                } else if (strncmp(check, "src=", 4) == 0) {
                    has_src = true;
                    break;
                }
            } else {
                if (*check == quote_char) {
                    in_quote = false;
                }
            }
            check++;
        }
        
        if (has_src) {
            // This is an external script, skip
            p = tag_end + 1;
            continue;
        }
        
        // Check for type="text/javascript" or no type (default)
        bool is_js = true;
        const char *type_attr = tag_start;
        while ((type_attr = strstr(type_attr, "type=")) != NULL && type_attr < tag_end) {
            // Check if this type= is inside quotes
            bool type_in_quote = false;
            char type_quote_char = 0;
            for (const char *c = tag_start; c < type_attr; c++) {
                if (!type_in_quote) {
                    if (*c == '"' || *c == '\'') {
                        type_in_quote = true;
                        type_quote_char = *c;
                    }
                } else {
                    if (*c == type_quote_char) {
                        type_in_quote = false;
                    }
                }
            }
            
            if (!type_in_quote) {
                // Check if it's JavaScript type
                const char *type_val = type_attr + 5;
                while (*type_val && isspace((unsigned char)*type_val)) type_val++;
                char quote = *type_val;
                if (quote == '"' || quote == '\'') {
                    type_val++;
                    if (strncmp(type_val, "text/javascript", 15) != 0 &&
                        strncmp(type_val, "application/javascript", 22) != 0 &&
                        strncmp(type_val, "module", 6) != 0) {
                        // Not JavaScript, skip
                        is_js = false;
                        break;
                    }
                }
            }
            type_attr++;
        }
        
        if (!is_js) {
            p = tag_end + 1;
            continue;
        }
        
        // Find the closing </script> tag using robust parser (handles strings)
        const char *content_start = tag_end + 1;
        const char *script_end = find_script_end(content_start);
        
        if (!script_end) {
            LOG_WARN("No closing </script> tag found");
            break;
        }
        
        size_t content_len = script_end - content_start;
        
        // Skip empty scripts or very short ones
        if (content_len < 50) {
            p = script_close_end(script_end);
            continue;
        }
        
        // Extract the script content with proper handling for large scripts
        char *script = (char*)malloc(content_len + 1);
        if (script) {
            memcpy(script, content_start, content_len);
            script[content_len] = '\0';
            
            // Only keep script if it has meaningful content
            if (content_len > 50) {
                out_scripts[count] = script;
                LOG_INFO("Extracted inline script %d: %zu bytes", count, content_len);
                count++;
            } else {
                free(script);
            }
        } else {
            LOG_ERROR("Failed to allocate %zu bytes for script", content_len + 1);
        }
        
        p = script_close_end(script_end);
    }
    
    LOG_INFO("Extracted %d inline initialization scripts", count);
    return count;
}

// Free script info array
static void free_script_infos(ScriptInfo *scripts, int count) {
    for (int i = 0; i < count; i++) {
        if (scripts[i].content) {
            free(scripts[i].content);
            scripts[i].content = NULL;
        }
    }
}

// Comparison function for qsort - sort by parse_order
static int compare_script_info(const void *a, const void *b) {
    const ScriptInfo *sa = (const ScriptInfo *)a;
    const ScriptInfo *sb = (const ScriptInfo *)b;
    return sa->parse_order - sb->parse_order;
}

// Extract all scripts (both external and inline) in parse order
// Returns number of scripts found, fills the scripts array
static int extract_scripts_in_order(const char *html, ScriptInfo *scripts, int max_scripts) {
    if (!html || !scripts || max_scripts <= 0) return 0;
    
    int count = 0;
    int parse_order = 0;
    const char *p = html;
    
    while ((p = strstr(p, "<script")) != NULL && count < max_scripts) {
        const char *tag_start = p;
        const char *tag_end = tag_start + 7; // Skip "<script"
        
        // Find end of opening tag properly (handling quotes)
        bool in_quote = false;
        char quote_char = 0;
        while (*tag_end) {
            if (!in_quote) {
                if (*tag_end == '"' || *tag_end == '\'') {
                    in_quote = true;
                    quote_char = *tag_end;
                } else if (*tag_end == '>') {
                    break;
                }
            } else {
                if (*tag_end == quote_char) {
                    in_quote = false;
                }
            }
            tag_end++;
        }
        
        if (*tag_end != '>') break; // No closing bracket found
        
        // Check for type attribute - must be JavaScript or module
        bool is_js = true;
        bool is_json_ld = false;
        char mime_type[64] = "text/javascript";  // Default MIME type
        bool has_src = false;
        const char *src_start = NULL;
        size_t src_len = 0;
        
        // Parse attributes within the tag
        const char *attr = tag_start + 7;  // After "<script"
        while (attr < tag_end) {
            // Skip whitespace
            while (attr < tag_end && isspace((unsigned char)*attr)) attr++;
            if (attr >= tag_end) break;
            
            // Check for src attribute
            if (strncasecmp(attr, "src=", 4) == 0) {
                has_src = true;
                attr += 4;
                while (attr < tag_end && isspace((unsigned char)*attr)) attr++;
                if (attr < tag_end) {
                    char quote = *attr;
                    if (quote == '"' || quote == '\'') {
                        attr++;  // Skip quote
                        src_start = attr;
                        const char *end = strchr(attr, quote);
                        if (end && end < tag_end) {
                            src_len = end - attr;
                            attr = end + 1;
                        }
                    } else {
                        // Unquoted src
                        src_start = attr;
                        while (attr < tag_end && !isspace((unsigned char)*attr)) attr++;
                        src_len = attr - src_start;
                    }
                }
                continue;
            }
            
            // Check for type attribute
            if (strncasecmp(attr, "type=", 5) == 0) {
                attr += 5;
                while (attr < tag_end && isspace((unsigned char)*attr)) attr++;
                if (attr < tag_end) {
                    char quote = *attr;
                    if (quote == '"' || quote == '\'') {
                        attr++;
                        const char *type_val = attr;
                        const char *end = strchr(attr, quote);
                        if (end && end < tag_end) {
                            size_t type_len = end - type_val;
                            // Store MIME type
                            if (type_len > 0 && type_len < sizeof(mime_type)) {
                                strncpy(mime_type, type_val, type_len);
                                mime_type[type_len] = '\0';
                            }
                            // Check if it's a valid JS type
                            if (type_len > 0 &&
                                strncasecmp(type_val, "text/javascript", 15) != 0 &&
                                strncasecmp(type_val, "application/javascript", 22) != 0 &&
                                strncasecmp(type_val, "module", 6) != 0) {
                                is_js = false;
                                // Check if it's JSON-LD
                                if (strncasecmp(type_val, "application/ld+json", 19) == 0) {
                                    is_json_ld = true;
                                }
                            }
                            attr = end + 1;
                        }
                    }
                }
                continue;
            }
            
            // Skip to next attribute
            attr++;
        }
        
        if (!is_js) {
            p = tag_end + 1;
            continue;
        }
        
        if (has_src && src_start && src_len > 0 && src_len < SCRIPT_URL_MAX_LEN) {
            // External script
            strncpy(scripts[count].url, src_start, src_len);
            scripts[count].url[src_len] = '\0';
            // HTML attribute values are entity-encoded (e.g. &amp; in query
            // strings); decode before resolving, like the DOM parser does.
            html_decode_entities(scripts[count].url, src_len);
            
            // Convert relative to absolute URL
            if (strncmp(scripts[count].url, "//", 2) == 0) {
                char temp[SCRIPT_URL_MAX_LEN];
                snprintf(temp, sizeof(temp), "https:%s", scripts[count].url);
                strcpy(scripts[count].url, temp);
            } else if (scripts[count].url[0] == '/') {
                char temp[SCRIPT_URL_MAX_LEN];
                snprintf(temp, sizeof(temp), "%s%s", cyber_get_origin_base(), scripts[count].url);
                strcpy(scripts[count].url, temp);
            } else if (strncmp(scripts[count].url, "http", 4) != 0) {
                // Skip non-HTTP URLs
                p = tag_end + 1;
                continue;
            }
            
            scripts[count].parse_order = parse_order++;
            scripts[count].type = SCRIPT_TYPE_EXTERNAL;
            strncpy(scripts[count].mime_type, mime_type, sizeof(scripts[count].mime_type) - 1);
            scripts[count].mime_type[sizeof(scripts[count].mime_type) - 1] = '\0';
            scripts[count].content = NULL;
            scripts[count].content_len = 0;
            
            LOG_INFO("Found external script [%d]: %.80s... (type: %s)", 
                     scripts[count].parse_order, scripts[count].url, mime_type);
            count++;
            p = tag_end + 1;
            
        } else {
            // Inline script - find the closing </script> tag
            const char *content_start = tag_end + 1;
            
            // Use robust script end finder that handles strings with </script>
            const char *script_end = find_script_end(content_start);
            
            if (!script_end) {
                LOG_WARN("No closing </script> tag found");
                break;
            }
            
            size_t content_len = script_end - content_start;
            
            // Skip empty scripts (a short one runs: "window.x=1" matters)
            if (content_len == 0) {
                p = script_close_end(script_end);
                continue;
            }
            
            // Warn about very large scripts but still process them
            if (content_len > 500000) {
                LOG_INFO("Found large inline script: %zu bytes (may be data payload)", content_len);
            }
            
            // Extract the script content with proper size handling for large payloads
            char *script_content = NULL;
            
            // For very large scripts, verify we can allocate the memory
            if (content_len > 1000000) {
                // Try to allocate, if it fails, skip this script
                script_content = (char*)malloc(content_len + 1);
                if (!script_content) {
                    LOG_ERROR("Failed to allocate %zu bytes for script content", content_len + 1);
                    p = script_close_end(script_end);
                    continue;
                }
            } else {
                script_content = (char*)malloc(content_len + 1);
                if (!script_content) {
                    LOG_ERROR("Failed to allocate %zu bytes for script content", content_len + 1);
                    p = script_close_end(script_end);
                    continue;
                }
            }
            
            memcpy(script_content, content_start, content_len);
            script_content[content_len] = '\0';
            
            scripts[count].url[0] = '\0';
            scripts[count].parse_order = parse_order++;
            scripts[count].type = SCRIPT_TYPE_INLINE;
            strncpy(scripts[count].mime_type, mime_type, sizeof(scripts[count].mime_type) - 1);
            scripts[count].mime_type[sizeof(scripts[count].mime_type) - 1] = '\0';
            scripts[count].content = script_content;
            scripts[count].content_len = content_len;
            
            LOG_INFO("Found inline script [%d]: %zu bytes (type: %s)", 
                     scripts[count].parse_order, content_len, mime_type);
            count++;
            
            p = script_close_end(script_end);
        }
    }
    
    LOG_INFO("Extracted %d scripts in parse order", count);
    return count;
}

int timer_process_due(JSContextHandle ctx);

// Pump timers and microtasks after a network response.
static void pump_timers_and_jobs_after_fetch(void) {
    if (!SAFE_VALID(g_js_context)) return;
    
    int iterations = 0;
    while (iterations < 20) {
        int processed = timer_process_due(g_js_context);
        int jobs = 0;
        JSContextHandle pctx = GC_HANDLE_NULL;
        JSRuntimeHandle rt = JS_GetRuntime(g_js_context);
        int ret;
        while ((ret = JS_ExecutePendingJob(rt, &pctx)) > 0) {
            jobs++;
        }
        (void)ret;
        if (processed == 0 && jobs == 0) break;
        iterations++;
    }
}

// Some third-party polyfills are not safe to execute inside this emulator.
// We let the ShadyDOM (webcomponents-sd) and ShadyCSS polyfills run unmodified
// so they can own shadow DOM.  Only skip polyfills that are genuinely
// incompatible with the engine itself.
static bool is_unsafe_external_script(const char *url) {
    if (!url) return false;
    /* custom-elements-es5-adapter is required by Polymer ES5 elements to
     * construct/stamp correctly.  It was previously skipped because the
     * engine's closure resolution for class constructors inside functions
     * was broken (js_op_define_class var-refs type confusion); that bug is
     * fixed, so allow the adapter to load.  CYBER_SKIP_ES5_ADAPTER=1
     * restores the old behavior. */
    static const char *skip_patterns[] = {
        NULL
    };
    if (cyber_getenv("CYBER_SKIP_ES5_ADAPTER")) {
        static const char *es5[] = { "custom-elements-es5-adapter", NULL };
        skip_patterns[0] = es5[0];
    }
    for (const char **p = skip_patterns; *p; p++) {
        if (strstr(url, *p)) return true;
    }
    return false;
}

// Execute all page scripts (inline + external) in document order.
// Fetches external scripts, runs everything through js_quickjs_exec_scripts,
// and pumps timers/microtasks after each network response.

/* ============================================================================
 * StrBuf - minimal growable string used by the script patching code
 * ============================================================================
 * Always NUL-terminated. Positions are byte offsets; SB_NPOS means "not found"
 * (like SB_NPOS). Declare locals with SB_AUTO to free them at scope
 * exit. Allocation failure aborts (as std::string would throw). */
typedef struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;
#define SB_NPOS ((size_t)-1)
#define SB_AUTO __attribute__((cleanup(sb_free)))

static void sb_free(StrBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}
static void sb_reserve(StrBuf *b, size_t need) {
    if (need + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 16;
    while (cap < need + 1) cap *= 2;
    char *d = (char *)realloc(b->data, cap);
    if (!d) abort();
    b->data = d;
    b->cap = cap;
}
static StrBuf sb_from(const char *data, size_t len) {
    StrBuf b = {0};
    sb_reserve(&b, len);
    memcpy(b.data, data, len);
    b.data[len] = '\0';
    b.len = len;
    return b;
}
static StrBuf sb_from_cstr(const char *str) { return sb_from(str, strlen(str)); }
/* Position of needle at or after from, or SB_NPOS. */
static size_t sb_find(const StrBuf *b, const char *needle, size_t from) {
    size_t n = strlen(needle);
    if (from > b->len || n > b->len - from) return SB_NPOS;
    for (size_t i = from; i + n <= b->len; i++) {
        if (memcmp(b->data + i, needle, n) == 0) return i;
    }
    return SB_NPOS;
}
static size_t sb_find_char(const StrBuf *b, char c, size_t from) {
    if (from >= b->len) return SB_NPOS;
    const char *q = (const char *)memchr(b->data + from, c, b->len - from);
    return q ? (size_t)(q - b->data) : SB_NPOS;
}
/* Replace count bytes at pos with str (count is clamped to the end). */
static void sb_replace(StrBuf *b, size_t pos, size_t count, const char *str) {
    if (pos > b->len) abort();
    if (count > b->len - pos) count = b->len - pos;
    size_t n = strlen(str);
    sb_reserve(b, b->len - count + n);
    memmove(b->data + pos + n, b->data + pos + count, b->len - pos - count + 1);
    memcpy(b->data + pos, str, n);
    b->len = b->len - count + n;
}
static void sb_insert(StrBuf *b, size_t pos, const char *str) { sb_replace(b, pos, 0, str); }
static StrBuf sb_substr(const StrBuf *b, size_t pos, size_t count) {
    if (pos > b->len) abort();
    if (count > b->len - pos) count = b->len - pos;
    return sb_from(b->data + pos, count);
}
/* Concatenation of a NULL-terminated list of C strings. */
static StrBuf sb_join(const char *first, ...) {
    StrBuf b = sb_from("", 0);
    va_list ap;
    va_start(ap, first);
    for (const char *p = first; p; p = va_arg(ap, const char *)) {
        size_t n = strlen(p);
        sb_reserve(&b, b.len + n);
        memcpy(b.data + b.len, p, n + 1);
        b.len += n;
    }
    va_end(ap);
    return b;
}

/* The inline player bootstrap sets window.ytplayer.config without width/height,
 * so base.js's player creation helper throws "missing height argument".
 * Inject sensible defaults so the player bootstrap completes.
 */
static void apply_youtube_player_bootstrap_patch(StrBuf *src) {
    const char *pat = "window.ytplayer.config={args:{raw_player_response:window.ytplayer.bootstrapPlayerResponse}};";
    size_t pos = sb_find(src, pat, 0);
    if (pos != SB_NPOS) {
        const char *repl = "window.ytplayer.config={args:{raw_player_response:window.ytplayer.bootstrapPlayerResponse},width:640,height:360};";
        sb_replace(src, pos, strlen(pat), repl);
        fprintf(stderr, "[PLAYER-BOOTSTRAP-PATCH] added width/height to ytplayer.config\n");
        fflush(stderr);
    }
}

/* The value of attribute `name` in the tag text [p, end), or NULL; *len
 * gets its length. */
static const char *tag_attr_value(const char *p, const char *end, const char *name, size_t *len)
{
    size_t nl = strlen(name);
    while (p < end) {
        while (p < end && (isspace((unsigned char)*p) || *p == '/')) p++;
        const char *an = p;
        while (p < end && *p != '=' && *p != '>' && !isspace((unsigned char)*p)) p++;
        size_t al = (size_t)(p - an);
        while (p < end && isspace((unsigned char)*p)) p++;
        const char *v = NULL;
        size_t vl = 0;
        if (p < end && *p == '=') {
            p++;
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p < end && (*p == '"' || *p == '\'')) {
                char q = *p++;
                v = p;
                while (p < end && *p != q) p++;
                vl = (size_t)(p - v);
                if (p < end) p++;
            } else {
                v = p;
                while (p < end && !isspace((unsigned char)*p) && *p != '>') p++;
                vl = (size_t)(p - v);
            }
        }
        if (al == nl && strncasecmp(an, name, nl) == 0) { *len = vl; return v ? v : ""; }
        if (al == 0 && p < end) p++;
    }
    return NULL;
}

/* Queue the download of every <link rel="stylesheet" href> in the page. */
static void prefetch_stylesheet_links(const char *html)
{
    for (const char *p = html; (p = strchr(p, '<')) != NULL; p++) {
        if (strncasecmp(p + 1, "link", 4) != 0 || !(isspace((unsigned char)p[5]) || p[5] == '/')) continue;
        const char *end = strchr(p, '>');
        if (!end) break;
        size_t rl = 0, hl = 0;
        const char *rel = tag_attr_value(p + 5, end, "rel", &rl);
        const char *href = tag_attr_value(p + 5, end, "href", &hl);
        bool sheet = false;
        for (const char *t = rel; t && t < rel + rl; ) {
            while (t < rel + rl && isspace((unsigned char)*t)) t++;
            const char *e = t;
            while (e < rel + rl && !isspace((unsigned char)*e)) e++;
            if (e - t == 10 && strncasecmp(t, "stylesheet", 10) == 0) sheet = true;
            t = e;
        }
        if (sheet && href && hl > 0 && hl < 4096) {
            char *u = (char *)malloc(hl + 1);
            if (u) {
                memcpy(u, href, hl);
                u[hl] = '\0';
                html_decode_entities(u, hl);
                css_layout_prefetch_stylesheet(u);
                free(u);
            }
        }
        p = end;
    }
}

/* Queue the download of an external script's src (or a script preload's
 * href), resolved as extract_scripts_in_order resolves it, so that the
 * fetch the page makes later finds it by the same URL. */

extern bool g_page_has_csp;
static bool g_scan_csp;       /* (the page has a Content-Security-Policy: what it may fetch is its policy's to say) */
/* (set by the tab: the page has a <canvas>, so its WebGL helper is worth starting now, while the page's scripts
 * still run, as a browser's GPU process is up before a page asks for a context) */
void (*g_preload_canvas_hook)(void);
static void prefetch_script_src(const char *v, size_t vl)
{
    if (!v || vl == 0 || vl >= SCRIPT_URL_MAX_LEN) return;
    if (g_scan_csp) return;
    char raw[SCRIPT_URL_MAX_LEN], url[SCRIPT_URL_MAX_LEN];
    memcpy(raw, v, vl);
    raw[vl] = '\0';
    html_decode_entities(raw, vl);
    if (strncmp(raw, "//", 2) == 0) snprintf(url, sizeof(url), "https:%s", raw);
    else if (raw[0] == '/') snprintf(url, sizeof(url), "%s%s", cyber_get_origin_base(), raw);
    else if ((strncasecmp(raw, "http:", 5) == 0 || strncasecmp(raw, "https:", 6) == 0)) snprintf(url, sizeof(url), "%s", raw);
    else return;
    if (!is_unsafe_external_script(url)) { http_note_url_destination(url, "script"); dom_fetch_prefetch(url); }
}

static void prefetch_sheet_href(const char *v, size_t vl)
{
    if (!v || vl == 0 || vl >= 4096) return;
    if (g_scan_csp) return;
    char *u = (char *)malloc(vl + 1);
    if (!u) return;
    memcpy(u, v, vl);
    u[vl] = '\0';
    html_decode_entities(u, vl);
    css_layout_prefetch_stylesheet(u);
    free(u);
}

static bool rel_has(const char *rel, size_t rl, const char *tok)
{
    size_t tl = strlen(tok);
    for (const char *t = rel; t && t < rel + rl; ) {
        while (t < rel + rl && isspace((unsigned char)*t)) t++;
        const char *e = t;
        while (e < rel + rl && !isspace((unsigned char)*e)) e++;
        if ((size_t)(e - t) == tl && strncasecmp(t, tok, tl) == 0) return true;
        t = e;
    }
    return false;
}

struct HtmlPreloadScan {
    char *buf;
    size_t len, cap;
    size_t pos;             /* scanned up to here */
    const char *close;      /* raw text (script, style, comment): what ends it */
};

HtmlPreloadScan *html_preload_scan_begin(void)
{
    g_scan_csp = false;
    return (HtmlPreloadScan *)calloc(1, sizeof(HtmlPreloadScan));
}

void html_preload_scan_end(HtmlPreloadScan *s)
{
    if (!s) return;
    free(s->buf);
    free(s);
}

static bool tag_is(const char *p, const char *end, const char *name)
{
    size_t n = strlen(name);
    if ((size_t)(end - p) < n + 1 || strncasecmp(p, name, n) != 0) return false;
    char c = p[n];
    return isspace((unsigned char)c) || c == '>' || c == '/';
}

/* Complete tags only: a tag (or raw text's end) cut by the end of what has
 * arrived is scanned when the rest comes. */
static void preload_scan_run(HtmlPreloadScan *s)
{
    const char *b = s->buf, *lim = s->buf + s->len;
    const char *p = b + s->pos;
    for (;;) {
        if (s->close) {
            size_t cl = strlen(s->close);
            const char *q = p;
            while (q + cl <= lim && strncasecmp(q, s->close, cl) != 0) q++;
            if (q + cl > lim) { p = q; break; }   /* (the close may straddle what comes next) */
            p = q + cl;
            s->close = NULL;
            continue;
        }
        p = memchr(p, '<', (size_t)(lim - p));
        if (!p) { p = lim; break; }
        if (lim - p < 4) break;
        if (strncmp(p, "<!--", 4) == 0) { s->close = "-->"; p += 4; continue; }
        const char *end = memchr(p, '>', (size_t)(lim - p));
        if (!end) break;
        const char *t = p + 1;
        size_t vl = 0, rl = 0;
        if (tag_is(t, end + 1, "script")) {
            const char *src = tag_attr_value(t + 6, end, "src", &vl);
            if (src) prefetch_script_src(src, vl);
            s->close = "</script";
        } else if (tag_is(t, end + 1, "style")) {
            s->close = "</style";
        } else if (tag_is(t, end + 1, "noscript") || tag_is(t, end + 1, "template")) {
            /* (Not loaded with scripting on; template contents are inert.) */
            s->close = t[0] == 'n' || t[0] == 'N' ? "</noscript" : "</template";
        } else if (tag_is(t, end + 1, "canvas")) {
            if (g_preload_canvas_hook) g_preload_canvas_hook();
        } else if (tag_is(t, end + 1, "meta")) {
            size_t hl = 0;
            const char *he = tag_attr_value(t + 4, end, "http-equiv", &hl);
            if (he && hl >= 23 && !strncasecmp(he, "content-security-policy", 23)) g_scan_csp = true;
        } else if (tag_is(t, end + 1, "link")) {
            const char *rel = tag_attr_value(t + 4, end, "rel", &rl);
            const char *href = tag_attr_value(t + 4, end, "href", &vl);
            if (rel && href) {
                if (rel_has(rel, rl, "stylesheet")) {
                    prefetch_sheet_href(href, vl);
                } else if (rel_has(rel, rl, "preload")) {
                    size_t al = 0;
                    const char *as = tag_attr_value(t + 4, end, "as", &al);
                    if (as && al == 6 && strncasecmp(as, "script", 6) == 0) prefetch_script_src(href, vl);
                    else if (as && al == 5 && strncasecmp(as, "style", 5) == 0) prefetch_sheet_href(href, vl);
                }
            }
        }
        p = end + 1;
    }
    s->pos = (size_t)(p - b);
}

void html_preload_scan_feed(HtmlPreloadScan *s, const char *data, size_t len)
{
    if (!s || !len) return;
    if (s->len + len + 1 > s->cap) {
        size_t cap = s->cap ? s->cap : 65536;
        while (s->len + len + 1 > cap) cap *= 2;
        char *nb = (char *)realloc(s->buf, cap);
        if (!nb) return;
        s->buf = nb;
        s->cap = cap;
    }
    memcpy(s->buf + s->len, data, len);
    s->len += len;
    s->buf[s->len] = '\0';
    preload_scan_run(s);
}

static void patch_loaded_script(ScriptInfo *si);

/* ============================================================================
 * Streaming the page (html_page_stream_*): scripts run where the parser
 * reaches them, against the document parsed so far.
 * ============================================================================ */


static const char *page_base_url(void);

/* The script's src resolved as extract_scripts_in_order resolves it (the
 * attribute value is decoded already), or false when it is not fetched.
 * A frame's page resolves against its own URL. */
static bool resolve_parser_script_url(const char *raw, char *url, size_t cap) {
    const char *base = page_base_url();
    if (base && base != g_cyber_start_url) {
        char *abs = wurl_resolve(base, raw);
        if (!abs || strlen(abs) >= cap) { free(abs); return false; }
        snprintf(url, cap, "%s", abs);
        free(abs);
        return true;
    }
    if (strncmp(raw, "//", 2) == 0) snprintf(url, cap, "https:%s", raw);
    else if (raw[0] == '/') snprintf(url, cap, "%s%s", cyber_get_origin_base(), raw);
    else if ((strncasecmp(raw, "http:", 5) == 0 || strncasecmp(raw, "https:", 6) == 0)) snprintf(url, cap, "%s", raw);
    else {
        /* A path relative to the document. */
        char *abs = wurl_resolve(g_cyber_start_url, raw);
        if (!abs || strlen(abs) >= cap) { free(abs); return false; }
        snprintf(url, cap, "%s", abs);
        free(abs);
    }
    return true;
}

/* What a script element's type and language attributes make it (HTML "prepare the script element"):
 * 0 nothing run, 1 a classic script, 2 a module.  The type: no attribute and no language, or empty,
 * classic; else trimmed of ASCII white space, a JavaScript MIME type essence (exactly, any case) is
 * classic and "module" a module.  No type but a language: "text/" + the language. */
int html_script_type_kind(const char *type, const char *lang) {
    char buf[96];
    bool from_lang = false;
    if (!type) {
        if (!lang || !lang[0]) return 1;
        snprintf(buf, sizeof buf, "text/%s", lang);
        type = buf;
        from_lang = true;
    } else if (!type[0]) return 1;
    const char *b = type, *e = type + strlen(type);
    /* (the type attribute's value stripped of white space; one made from the language, as it is) */
    while (!from_lang && b < e && (*b == ' ' || *b == '\t' || *b == '\n' || *b == '\f' || *b == '\r')) b++;
    while (!from_lang && e > b && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\f' || e[-1] == '\r')) e--;
    size_t n = (size_t)(e - b);
    if (n == 6 && !strncasecmp(b, "module", 6)) return 2;
    static const char *const js[] = { "application/ecmascript", "application/javascript", "application/x-ecmascript",
        "application/x-javascript", "text/ecmascript", "text/javascript", "text/javascript1.0", "text/javascript1.1",
        "text/javascript1.2", "text/javascript1.3", "text/javascript1.4", "text/javascript1.5", "text/jscript",
        "text/livescript", "text/x-ecmascript", "text/x-javascript" };
    for (size_t i = 0; i < sizeof js / sizeof js[0]; i++)
        if (strlen(js[i]) == n && !strncasecmp(b, js[i], n) && memchr(b, 0, n) == NULL) return 1;
    return 0;
}

/* Whether a <script type> is run: a classic script or a module. */
static bool parser_script_type_runs(const char *type) {
    return html_script_type_kind(type, NULL) != 0;
}

/* Load a parser-inserted script's source as html_execute_page_scripts does
 * (fetch with the checks and patches, or the inline text with the player
 * bootstrap patch).  Returns malloc'd source, or NULL when it does not run. */
/* (Content Security Policy, browser/dom_api.c: the script being loaded, when its redirects are to be checked) */
int dom_csp_check(JSContextHandle ctx, const char *kind, const char *url, GCValue el, int flags);
bool dom_csp_inline(JSContextHandle ctx, GCValue el, const char *text, size_t len, const char *kind);
bool dom_csp_fetch(JSContextHandle ctx, const char *kind, GCValue el, int flags, const char *url, HttpBuffer *out, char *err, size_t errlen);
static JSContextHandle g_csp_ctx;
static GCValue g_csp_el;
static bool g_csp_redir;


static char *load_parser_script(NodeId node, size_t *out_len) {
    if (!html_script_type_kind(dom_get_attr_str(node, "type"), dom_ns(node) == DOM_NS_HTML ? dom_get_attr_str(node, "language") : NULL)) return NULL;
    const char *src = dom_get_attr_str(node, "src");
    if (src && src[0] && strlen(src) < SCRIPT_URL_MAX_LEN) {
        char url[SCRIPT_URL_MAX_LEN];
        if (!resolve_parser_script_url(src, url, sizeof(url))) return NULL;
        if (is_unsafe_external_script(url)) {
            LOG_WARN("Skipping unsafe external script: %.200s", url);
            return NULL;
        }
        HttpBuffer buffer = {0};
        char error[256] = {0};
        bool ok;
        {
            CP_SCOPE_CAT("fetch-external-script", "net");
            http_note_url_destination(url, dom_get_attr_str(node, "crossorigin") || html_script_type_kind(dom_get_attr_str(node, "type"), NULL) == 2 ? "script:cors" : "script");
            if (g_csp_redir) {
                ok = dom_csp_fetch(g_csp_ctx, "script", g_csp_el, 2, url, &buffer, error, sizeof(error));
                if (buffer.headers) { free(buffer.headers); buffer.headers = NULL; }
            } else ok = dom_fetch_script(url, &buffer, error, sizeof(error));
        }
        if (!getenv("CYBER_QUIET")) fprintf(stderr, "[html_extract] FETCH external script: %.200s result=%s size=%zu\n",
                url, ok ? "ok" : "fail", ok ? buffer.size : 0);
        extern bool dom_script_mime_blocked(const char *h, size_t n);
        if (ok && dom_script_mime_blocked(buffer.headers, buffer.headers ? buffer.headers_size : 0)) ok = false;
        extern void dom_script_transcode(const char *h, size_t hn, char **data, size_t *size);
        if (ok && html_script_type_kind(dom_get_attr_str(node, "type"), NULL) != 2) dom_script_transcode(buffer.headers, buffer.headers ? buffer.headers_size : 0, &buffer.data, &buffer.size);
        if (!ok || !buffer.data || !buffer.size) {
            LOG_WARN("Failed to fetch script %.200s: %s", url, error);
            http_free_buffer(&buffer);
            return NULL;
        }
        const char *c = buffer.data;
        while (*c && (isspace((unsigned char)*c) || (unsigned char)*c == 0xEF ||
                      (unsigned char)*c == 0xBB || (unsigned char)*c == 0xBF)) c++;
        if (strncasecmp(c, "<!doctype", 9) == 0 || strncasecmp(c, "<html", 5) == 0 ||
            strncasecmp(c, "<?xml", 5) == 0 || buffer.size > 64 * 1024 * 1024) {
            LOG_WARN("Script %.200s is not runnable JS, skipping", url);
            http_free_buffer(&buffer);
            return NULL;
        }
        ScriptInfo si;
        memset(&si, 0, sizeof(si));
        si.type = SCRIPT_TYPE_EXTERNAL;
        snprintf(si.url, sizeof(si.url), "%s", url);
        si.content = buffer.data;
        si.content_len = buffer.size;
        patch_loaded_script(&si);
        *out_len = si.content_len;
        return (char *)si.content;
    }
    /* Inline: the element's text. */
    StrBuf text SB_AUTO = sb_from("", 0);
    for (NodeId t = dom_first_child(node); t; t = dom_next_sibling(t)) {
        uint32_t n = 0;
        const char *s = dom_kind(t) == DOM_K_TEXT || dom_kind(t) == DOM_K_CDATA ? dom_text(t, &n) : NULL;
        if (s && n) sb_insert(&text, text.len, s);   /* (text data is NUL-terminated) */
    }
    if (!text.len) return NULL;
    apply_youtube_player_bootstrap_patch(&text);
    char *out = (char *)malloc(text.len + 1);
    if (!out) return NULL;
    memcpy(out, text.data, text.len);
    out[text.len] = '\0';
    *out_len = text.len;
    return out;
}

static void gc_value_root(GCValue v, bool add) {
    if (!JS_IsObject(v)) return;
    GCHandle h = GC_VALUE_GET_HANDLE(v);
    if (h == GC_HANDLE_NULL) return;
    if (add) gc_add_root(h); else gc_remove_root(h);
}

/* How a parser-inserted script runs (HTML §4.12.1.1 "prepare the script
 * element"): blocking the parser where it is; as soon as it is downloaded
 * (async); or once the page is parsed, in document order (defer, and
 * modules). */
enum { PS_SKIP, PS_BLOCKING, PS_ASYNC, PS_DEFER };

static void register_import_map(NodeId node);

/* (a classic script with for and event attributes: run only for="window" event="onload" / "onload()", HTML 4.12.1.1 prepare step 18) */
static bool script_for_event_skips(NodeId n) {
    const char *fo = dom_get_attr_str(n, "for"), *ev = dom_get_attr_str(n, "event");
    if (!fo || !ev) return false;
    const char *a = fo, *b = ev;
    while (*a == ' ' || *a == '\t' || *a == '\n' || *a == '\f' || *a == '\r') a++;
    while (*b == ' ' || *b == '\t' || *b == '\n' || *b == '\f' || *b == '\r') b++;
    size_t la = strlen(a), lb = strlen(b);
    while (la && (a[la - 1] == ' ' || a[la - 1] == '\t' || a[la - 1] == '\n' || a[la - 1] == '\f' || a[la - 1] == '\r')) la--;
    while (lb && (b[lb - 1] == ' ' || b[lb - 1] == '\t' || b[lb - 1] == '\n' || b[lb - 1] == '\f' || b[lb - 1] == '\r')) lb--;
    if (!(la == 6 && !strncasecmp(a, "window", 6))) return true;
    if (!((lb == 6 && !strncasecmp(b, "onload", 6)) || (lb == 8 && !strncasecmp(b, "onload()", 8)))) return true;
    return false;
}

static int classify_parser_script(NodeId node, char *url, size_t cap) {
    url[0] = '\0';
    const char *type = dom_get_attr_str(node, "type");
    if (type && strcasecmp(type, "importmap") == 0) { register_import_map(node); return PS_SKIP; }
    if (!parser_script_type_runs(type)) return PS_SKIP;
    bool module = html_script_type_kind(type, NULL) == 2;
    /* nomodule: for browsers without modules */
    if (!module && dom_get_attr_str(node, "nomodule")) return PS_SKIP;
    if (!module && script_for_event_skips(node)) return PS_SKIP;
    const char *src = dom_get_attr_str(node, "src");
    bool external = src && src[0];
    if (external && (strlen(src) >= cap || !resolve_parser_script_url(src, url, cap))) return PS_SKIP;
    if ((external || module) && dom_get_attr_str(node, "async")) return PS_ASYNC;
    if (module || (external && dom_get_attr_str(node, "defer"))) return PS_DEFER;
    return PS_BLOCKING;
}

typedef struct QueuedScript {
    struct QueuedScript *next;
    GCValue script;                         /* rooted while queued */
    char url[SCRIPT_URL_MAX_LEN];           /* "" for an inline module */
} QueuedScript;

typedef struct ScriptQueue { QueuedScript *head, *tail; } ScriptQueue;

struct HtmlPageStream {
    bool fed;   /* (data came: a byte order mark only at the very start) */
    JSContextHandle ctx;        /* the document's realm */
    char base_url[SCRIPT_URL_MAX_LEN];  /* "" for the main page (g_cyber_start_url) */
    HtmlPageStream *prev;       /* the page being parsed when this one began */
    HtmlDocStream *doc;
    bool doc_ended;             /* parsing is over (deferred scripts may run) */
    bool final_parse;           /* the rest of the document is here: its scripts don't stop to run timers before it is parsed */
    bool script_created;        /* opened by document.open(): writes append */
    int run, ok;                /* scripts run, and run without an exception */
    size_t src_cursor;          /* (where the last inline script's text was found in the source: the next is looked for after it) */
    bool frame;                 /* a frame's page */
    bool normalized;
    int blocking_depth;         /* parser-blocking scripts on the stack */
    int nonblocking_external;   /* async / defer external scripts running */
    GCValue pending;            /* (rooted) an external script a write met: it
                                 * runs after the script that wrote it */
    ScriptQueue async, defer;
    bool hold_async;            /* (a chunk being parsed: async scripts ready wait for its end, html_page_stream_run_async) */
    bool xml;                   /* an XML page: kept whole and parsed at the end */
    char xml_mime[64];
    char *xml_buf;
    size_t xml_len, xml_cap;
    /* (bytes from the network: their encoding sniffed from the first 1024, HTML 13.2.3, and decoded to UTF-8) */
    bool bytes;
    bool enc_done;
    char enc[32], hdr_label[64], inherit[32];
    char *sniff;
    size_t sniff_n, sniff_cap;
    char held[4];
    size_t held_n;
    EncDecoder *decoder;            /* (the document's encoding's decoder, for its whole stream: encoding_std.c) */
};

/* The page being parsed, which document.write writes into. */
static HtmlPageStream *g_page;
/* A document.open()ed page that document.close() has not ended. */
static HtmlPageStream *g_opened;

static const char *page_base_url(void) {
    return g_page && g_page->base_url[0] ? g_page->base_url : g_cyber_start_url;
}

/* An inline <script type="importmap"> of the main page (an external one is
 * an error, HTML §4.12.1.1; a frame's would need a map per realm). */
static void register_import_map(NodeId node) {
    /* (the realm's own map, importmap.js: what import.meta.resolve goes by) */
    {
        JSContextHandle rc = dom_realm_of_node(node);
        if (!SAFE_VALID(rc)) rc = g_js_context;
        if (SAFE_VALID(rc)) {
            GCValue fn = JS_GetPropertyStr(rc, JS_GetGlobalObject(rc), "__cyberImportMapScript");
            GCValue el = dom_js(rc, node);
            if (JS_IsFunction(rc, fn) && JS_IsObject(el)) {
                GCValue r = JS_Call(rc, fn, JS_UNDEFINED, 1, &el);
                if (JS_IsException(r)) JS_GetException(rc);
            }
        }
    }
    if (!g_page || g_page->frame) return;
    const char *src = dom_get_attr_str(node, "src");
    if (src && src[0]) return;
    StrBuf text SB_AUTO = sb_from("", 0);
    for (NodeId t = dom_first_child(node); t; t = dom_next_sibling(t)) {
        uint32_t n = 0;
        const char *s = dom_kind(t) == DOM_K_TEXT || dom_kind(t) == DOM_K_CDATA ? dom_text(t, &n) : NULL;
        if (s && n) sb_insert(&text, text.len, s);
    }
    if (text.len) import_map_add(text.data, text.len, page_base_url());
}

static void queue_push(ScriptQueue *q, GCValue script, const char *url, bool prefetch) {
    QueuedScript *e = (QueuedScript *)calloc(1, sizeof(*e));
    if (!e) return;
    e->script = script;
    gc_value_root(script, true);
    snprintf(e->url, sizeof(e->url), "%s", url);
    if (url[0]) {
        extern void dom_note_request(JSContextHandle ctx, GCValue el, const char *url, const char *dest);
        const char *dn = html_script_type_kind(dom_get_attr_str(dom_node_of(script), "type"), NULL) == 2 || dom_get_attr_str(dom_node_of(script), "crossorigin") ? "script:cors" : "script";
        if (g_js_context) dom_note_request(g_js_context, script, url, dn); else http_note_url_destination(url, dn);
    }
    if (url[0] && prefetch) dom_fetch_prefetch(url);
    if (q->tail) q->tail->next = e; else q->head = e;
    q->tail = e;
}

/* Declarative shadow roots the parser made with shadowrootadoptedstylesheets: their sheets adopted (platform_api.js
 * __cyberAdoptDeclared), before script can look at them. */
static void drain_dsd_sheets(JSContextHandle ctx) {
    extern bool dom_parse_dsd_sheets_take(NodeId *host, char **spec);
    NodeId host;
    char *spec;
    while (dom_parse_dsd_sheets_take(&host, &spec)) {
        GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberAdoptDeclared");
        NodeId f = dom_valid(host) ? dom_shadow_root(host) : DOM_NULL;
        if (f && JS_IsFunction(ctx, fn)) {
            GCValue el = dom_js(ctx, host);
            /* (its shadow root's object: made by the getter, which hides a closed one) */
            GCValue g = JS_GetPropertyStr(ctx, el, "shadowRoot");
            (void)g;
            GCValue sr = JS_GetPropertyStr(ctx, el, "__shadowRoot");
            if (JS_IsObject(sr)) {
                GCValue args[2] = { sr, JS_NewString(ctx, spec) };
                GCValue r = JS_Call(ctx, fn, JS_UNDEFINED, 2, args);
                if (JS_IsException(r)) JS_GetException(ctx);
            }
        }
        free(spec);
    }
}

void timer_microtask_checkpoint(JSContextHandle ctx);
static void run_script(HtmlPageStream *ps, GCValue script, bool nonblocking_external) {
    JSContextHandle ctx = ps->ctx;
    drain_dsd_sheets(ctx);
    if (!ps->normalized) {
        /* As before the whole-page run: polyfills read documentElement.style. */
        const char *guard = "(function(){var de=document.documentElement;"
            "if(de&&(!de.style||typeof de.style!='object')) de.style={};})();";
        JS_Eval(ctx, guard, strlen(guard), "<dom_normalize>", JS_EVAL_TYPE_GLOBAL);
        ps->normalized = true;
    }
    size_t len = 0;
    GCValue redir = JS_GetPropertyStr(ctx, script, "__cyber_csp_redir");
    g_csp_redir = JS_ToBool(ctx, redir) > 0;
    g_csp_ctx = ctx;
    g_csp_el = script;
    extern double page_load_trace_clock(void);
    double lw0_ = page_load_trace_clock();
    char *src = load_parser_script(dom_node_of(script), &len);
    if (lw0_ > 0.0 && page_load_trace_clock() - lw0_ >= 1.0)
        fprintf(stderr, "[load-trace] %.1f script text waited for: %.1f ms\n", lw0_, page_load_trace_clock() - lw0_);
    g_csp_redir = false;
    { extern void dom_csp_parsed_styles(JSContextHandle ctx); dom_csp_parsed_styles(ctx); }
    if (!src) return;
    {
        const char *as = dom_get_attr_str(dom_node_of(script), "src");
        if (!(as && as[0]) && !dom_csp_inline(ctx, script, src, len, "script-parser")) { free(src); return; }
    }
    /* A module is named by its URL (the document's for an inline one), which
     * its imports resolve against; currentScript is null while it runs. */
    NodeId node = dom_node_of(script);
    const char *type = dom_get_attr_str(node, "type");
    bool module = html_script_type_kind(type, NULL) == 2;
    char module_url[SCRIPT_URL_MAX_LEN];
    if (module) {
        const char *s = dom_get_attr_str(node, "src");
        if (!(s && s[0] && resolve_parser_script_url(s, module_url, sizeof(module_url))))
            snprintf(module_url, sizeof(module_url), "%s", page_base_url() ? page_base_url() : "<inline module>");
    }
    GCValue doc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
    dom_doc_set(ctx, doc, "currentScript", module ? JS_NULL : script);
    /* (its errors' file and line: the script's URL, or the document's and the line its text starts on; dom_events.js reportError) */
    if (!module) {
        char key[32], surl[SCRIPT_URL_MAX_LEN];
        snprintf(key, sizeof key, "<script_%d>", ps->run);
        const char *ssrc = dom_get_attr_str(node, "src"), *fu = NULL;
        int off = 0;
        if (ssrc && ssrc[0] && resolve_parser_script_url(ssrc, surl, sizeof surl)) fu = surl;
        else {
            extern const char *g_cyber_start_url;
            fu = ps->base_url[0] ? ps->base_url : (g_cyber_start_url ? g_cyber_start_url : "");
            size_t dl = 0;
            const char *ds = ps->doc ? html_doc_stream_source(ps->doc, &dl) : NULL;
            size_t nl = len < 64 ? len : 64;
            if (ds && nl > 0 && ps->src_cursor <= dl) {
                for (size_t p = ps->src_cursor; p + nl <= dl; p++) {
                    if (ds[p] != src[0] || memcmp(ds + p, src, nl)) continue;
                    for (size_t q = 0; q < p; q++) if (ds[q] == '\n') off++;
                    ps->src_cursor = p + nl;
                    break;
                }
            }
        }
        GCValue g = JS_GetGlobalObject(ctx), map = JS_GetPropertyStr(ctx, g, "__cyberScriptMap");
        if (!JS_IsObject(map)) { map = JS_NewObject(ctx); JS_DefinePropertyValueStr(ctx, g, "__cyberScriptMap", map, JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE); }
        GCValue ent = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, ent, 0, JS_NewString(ctx, fu));
        JS_SetPropertyUint32(ctx, ent, 1, JS_NewInt32(ctx, off));
        JS_SetPropertyStr(ctx, map, key, ent);
    }
    /* (a script that names WebGL: the web-GPU process asked for now, as for a <canvas> the preload scanner sees,
     * so that it has made its WebGL device by the time the context is asked for.  YouTube's watch page: its
     * player script names it, and a context asked for 2.5 s later waited ~180 ms for the device) */
    static bool gl_named_;
    if (!gl_named_ && g_preload_canvas_hook && len >= 5) {
        for (const char *p = src, *e = src + len - 4; (p = memchr(p, 'w', (size_t)(e - p))) != NULL; p++)
            if (p[1] == 'e' && p[2] == 'b' && p[3] == 'g' && p[4] == 'l') { gl_named_ = true; g_preload_canvas_hook(); break; }
    }
    double lt0_ = page_load_trace_clock();
    if (nonblocking_external) ps->nonblocking_external++;
    /* (the page's parser: the pump after its script holds the page's delayed timeouts until the parser waits for
     * bytes or is done, as Chrome fires no timer while it has HTML to parse (timer_api.c timer_held: which ones);
     * the browser's own tasks (port messages, import()), network completions, fetched scripts and rendering still
     * run.  Google Docs: its timer chain ran between its document's model chunks, loading kix_app, docos and
     * tertiary before DOMContentLoaded and holding the load event ~1.6 s.  CYBER_PARSER_HOLD=0: off) */
    static int phold_ = -1;
    if (phold_ < 0) { const char *e_ = getenv("CYBER_PARSER_HOLD"); phold_ = !(e_ && e_[0] == '0'); }
    extern int g_timer_parser_hold;
    int hold_was_ = g_timer_parser_hold;
    if (phold_ && !ps->frame) g_timer_parser_hold = 1;
    if (js_quickjs_exec_script(ctx, src, len, ps->run, 0, ps->blocking_depth <= 1, module ? module_url : NULL)) ps->ok++;
    g_timer_parser_hold = hold_was_;
    if (nonblocking_external) ps->nonblocking_external--;
    if (lt0_ > 0.0) {   /* (CYBER_LOAD_TRACE) */
        const char *ssrc_ = dom_get_attr_str(node, "src");
        fprintf(stderr, "[load-trace] %.1f script %.80s (%zu bytes%s): %.1f ms\n", lt0_, ssrc_ && ssrc_[0] ? ssrc_ : "inline", len,
                nonblocking_external ? ", async/defer" : "", page_load_trace_clock() - lt0_);
    }
    ps->run++;
    dom_doc_set(ctx, doc, "currentScript", JS_NULL);
    free(src);
    if (!ps->frame) page_rendering_opportunity();      /* (a task boundary) */
}

static void run_blocking(HtmlPageStream *ps, GCValue script) {
    ps->blocking_depth++;
    run_script(ps, script, false);
    ps->blocking_depth--;
}

/* Async scripts whose source is here run now (in the order they finish). */
static void run_ready_async(HtmlPageStream *ps, bool wait) {
    for (QueuedScript **pp = &ps->async.head; *pp; ) {
        QueuedScript *e = *pp;
        if (!wait && e->url[0] && !dom_fetch_ready(e->url)) { pp = &e->next; continue; }
        *pp = e->next;
        if (ps->async.tail == e) {
            ps->async.tail = NULL;
            for (QueuedScript *t = ps->async.head; t; t = t->next) ps->async.tail = t;
        }
        run_script(ps, e->script, e->url[0] != '\0');
        gc_value_root(e->script, false);
        free(e);
        pp = &ps->async.head;       /* (it may have queued or run others) */
    }
}

/* Async scripts of the main page still downloading when its parsing ended: they don't hold DOMContentLoaded (HTML
 * "the end" waits for the deferred ones only).  Each runs once its prefetch is in, from a task; the load event waits
 * for them (page_engine.c).  CYBER_ASYNC_HOLDS_DCL=1: waited for before DOMContentLoaded, as before. */
static QueuedScript *g_late_async;
static JSContextHandle g_late_ctx;
static int g_late_run = 1000000;
static bool g_late_armed;
int html_late_async_pending(void) {
    int n = 0;
    for (QueuedScript *e = g_late_async; e; e = e->next) n++;
    return n;
}
static void late_async_arm(JSContextHandle ctx);
void html_late_async_poll(JSContextHandle ctx) {
    if (!g_late_async || ctx != g_late_ctx || !SAFE_VALID(ctx)) return;
    for (QueuedScript **pp = &g_late_async; *pp; ) {
        QueuedScript *e = *pp;
        if (dom_fetch_outcome(e->url) == 0) { pp = &e->next; continue; }
        *pp = e->next;
        HtmlPageStream *tmp = (HtmlPageStream *)calloc(1, sizeof(*tmp));
        if (tmp) {
            tmp->ctx = ctx;
            tmp->normalized = true;
            tmp->run = g_late_run;
            run_script(tmp, e->script, true);
            g_late_run = tmp->run;
            free(tmp);
        }
        gc_value_root(e->script, false);
        free(e);
        pp = &g_late_async;     /* (it may have changed the list: a new document) */
        if (ctx != g_late_ctx) return;
    }
    if (g_late_async) late_async_arm(ctx);
}
static GCValue js_late_async_task(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    (void)this_val; (void)argc; (void)argv;
    g_late_armed = false;
    html_late_async_poll(ctx);
    return JS_UNDEFINED;
}
static void late_async_arm(JSContextHandle ctx) {
    if (g_late_armed) return;
    GCValue g = JS_GetGlobalObject(ctx);
    GCValue st = JS_GetPropertyStr(ctx, g, "setTimeout");
    if (!JS_IsFunction(ctx, st)) return;
    GCValue a[2] = { JS_NewCFunction(ctx, js_late_async_task, "lateAsync", 0), JS_NewInt32(ctx, 10) };
    GCValue r = JS_Call(ctx, st, g, 2, a);
    if (JS_IsException(r)) JS_GetException(ctx);
    else g_late_armed = true;
}
static void late_async_drop(void) {
    bool live = SAFE_VALID(g_late_ctx);
    while (g_late_async) {
        QueuedScript *e = g_late_async;
        g_late_async = e->next;
        if (live) gc_value_root(e->script, false);
        free(e);
    }
    g_late_armed = false;
}

/* A script element the parser has just inserted. */
void timer_microtask_checkpoint(JSContextHandle ctx);

static void dispatch_parser_script(HtmlPageStream *ps, GCValue script) {
    char url[SCRIPT_URL_MAX_LEN];
    /* (what ran before it finishes first: HTML "prepare the script element"
     * performs a checkpoint when the stack is empty) */
    timer_microtask_checkpoint(ps->ctx);
    /* (what the parser built so far, settled for the script: the selects' <selectedcontent>s, form_controls.js) */
    {
        GCValue g_ = JS_GetGlobalObject(ps->ctx);
        GCValue fn_ = JS_GetPropertyStr(ps->ctx, g_, "__cyberBeforeParserScript");
        if (JS_IsFunction(ps->ctx, fn_)) { GCValue r_ = JS_Call(ps->ctx, fn_, g_, 0, NULL); if (JS_IsException(r_)) JS_GetException(ps->ctx); }
    }
    /* (an empty script with no src has not started: text given it later
     * runs, HTML "prepare the script element") */
    NodeId sn = dom_node_of(script);
    extern void dom_tt_script_trust(JSContextHandle ctx, GCValue script);
    if (sn && !dom_first_child(sn) && dom_attr_index_qualified(sn, "src", 3) < 0) {
        g_dom.flags[dom_slot(sn)] &= (uint16_t)~DOMF_PARSER_SCRIPT;
        JS_SetPropertyStr(ps->ctx, script, "__cyber_parser_script", JS_FALSE);
        dom_tt_script_trust(ps->ctx, script);
        return;
    }
    int kind = classify_parser_script(dom_node_of(script), url, sizeof(url));
    /* (a type that is no script's: not started, HTML "prepare the script element" step 9, so it may run once inserted
     * again with another type; its text as the parser gave it is trusted, Trusted Types [[ScriptText]]) */
    if (kind == PS_SKIP && sn) {
        const char *ty_ = dom_get_attr_str(sn, "type");
        if (!(ty_ && !strcasecmp(ty_, "importmap")) && !parser_script_type_runs(ty_)) {
            g_dom.flags[dom_slot(sn)] &= (uint16_t)~DOMF_PARSER_SCRIPT;
            JS_SetPropertyStr(ps->ctx, script, "__cyber_parser_script", JS_FALSE);
            dom_tt_script_trust(ps->ctx, script);
            return;
        }
    }
    /* (an external script its document's policy blocks: not fetched; csp.js fires its error event) */
    int csp = 1;
    if (kind != PS_SKIP && url[0]) {
        csp = dom_csp_check(ps->ctx, "script", url, script, 2);
        if (!csp) return;
        /* (its redirects not asked again: a parser script loads prefetched, the policy's or not) */
        csp = 1;
    }
    switch (kind) {
    case PS_BLOCKING: run_blocking(ps, script); break;
    case PS_ASYNC:    queue_push(&ps->async, script, url, csp != 2); break;
    case PS_DEFER:    queue_push(&ps->defer, script, url, csp != 2); break;
    default:          break;
    }
}

static void page_stream_run(HtmlPageStream *ps, bool final) {
    for (;;) {
        if (!ps->hold_async) run_ready_async(ps, false);
        if (JS_IsObject(ps->pending)) {
            GCValue s = ps->pending;
            ps->pending = JS_NULL;
            run_blocking(ps, s);
            gc_value_root(s, false);
            continue;
        }
        GCValue script = html_doc_stream_step(ps->doc, final);
        if (!JS_IsObject(script)) return;
        dispatch_parser_script(ps, script);
    }
}

/* document.write from a parser-blocking script: the markup goes in at the
 * insertion point and is parsed now, up to that point (HTML §8.4.3); inline
 * scripts in it run before write returns, an external one after the script
 * that wrote it. */
static void page_stream_write(HtmlPageStream *ps, const char *data, size_t len) {
    DomStream *st = html_doc_stream_parser(ps->doc);
    dom_stream_insert(st, data, len);
    if (JS_IsObject(ps->pending)) return;   /* the parser waits for that script */
    for (;;) {
        size_t ip = dom_stream_insertion_point(st), len0 = 0, len1 = 0;
        dom_stream_set_limit(st, ip);
        GCValue script = html_doc_stream_step(ps->doc, false);
        dom_stream_set_limit(st, 0);
        if (!JS_IsObject(script)) { dom_stream_set_insertion_point(st, ip); return; }
        char url[SCRIPT_URL_MAX_LEN];
        int kind = classify_parser_script(dom_node_of(script), url, sizeof(url));
        if (kind == PS_BLOCKING && url[0]) {
            ps->pending = script;
            gc_value_root(script, true);
            dom_stream_set_insertion_point(st, ip);
            return;
        }
        html_doc_stream_source(ps->doc, &len0);
        if (kind == PS_BLOCKING) run_blocking(ps, script);
        else if (kind != PS_SKIP) queue_push(kind == PS_ASYNC ? &ps->async : &ps->defer, script, url, true);
        /* The writer's insertion point, past what that script wrote. */
        html_doc_stream_source(ps->doc, &len1);
        dom_stream_set_insertion_point(st, ip + (len1 - len0));
    }
}

/* document.open(): the document is replaced by a page the script writes. */
static HtmlPageStream *page_stream_open(void) {
    HtmlPageStream *ps = html_page_stream_begin();
    if (ps) ps->script_created = true;
    return ps;
}

/* (HTML "throw-on-dynamic-markup-insertion counter": the parser creating custom elements, html_dom.c) */
int g_tomi_counter;
extern GCValue throw_dom_exception(JSContextHandle ctx, const char *name, const char *msg);
static GCValue js_document_write_common(JSContextHandle ctx, int argc, GCValue *argv, bool newline) {
    StrBuf text SB_AUTO = sb_from("", 0);
    for (int i = 0; i < argc; i++) {
        size_t n = 0;
        const char *s = JS_ToCStringLen(ctx, &n, argv[i]);
        if (!s) return JS_EXCEPTION;
        if (n) sb_insert(&text, text.len, s);   /* (the GC frees the string) */
    }
    if (newline) sb_insert(&text, text.len, "\n");
    HtmlPageStream *ps = g_page;
    if (ps && !ps->doc_ended && (ps->blocking_depth > 0 || ps->script_created) && !ps->nonblocking_external) {
        if (ps->blocking_depth > 0) page_stream_write(ps, text.data, text.len);
        else html_page_stream_feed(ps, text.data, text.len);
        return JS_UNDEFINED;
    }
    if (ps) {
        /* No insertion point (an async or deferred external script, a timer
         * or event while the page loads): ignored, as browsers do, rather
         * than replacing the document being loaded. */
        platform_log(LOG_LEVEL_WARN, "dom", "document.write() with no insertion point was ignored");
        return JS_UNDEFINED;
    }
    /* After the page has loaded: an implicit document.open(). */
    if (!g_opened) g_opened = page_stream_open();
    if (g_opened) html_page_stream_feed(g_opened, text.data, text.len);
    return JS_UNDEFINED;
}

/* (is this the document of the page, or the one being parsed in this realm?  The page's
 * stream writes those; any other, a frame's after it loaded, is written directly) */
static bool doc_is_streamed(JSContextHandle ctx, GCValue doc_val) {
    NodeId d = dom_node_of(doc_val);
    if (SAFE_VALID(g_js_context) && d == dom_node_of(JS_GetPropertyStr(g_js_context, JS_GetGlobalObject(g_js_context), "document"))) return true;
    return g_page && g_page->ctx == ctx && d == dom_node_of(JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document"));
}
static GCValue js_document_proto_w(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
static GCValue js_document_proto_wl(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
static GCValue js_document_proto_open(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);
static GCValue js_document_proto_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv);

static struct HtmlPageStream *g_frame_write;
static NodeId g_frame_write_doc;
static GCValue js_document_write(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (g_tomi_counter > 0) return throw_dom_exception(ctx, "InvalidStateError", "The document cannot be written while a custom element is being created for the parser.");
    /* (a frame's document another realm is writing: that stream, its own write methods notwithstanding) */
    if (g_frame_write && g_frame_write_doc == dom_node_of(this_val)) return js_document_proto_w(ctx, this_val, argc, argv);
    if (!doc_is_streamed(ctx, this_val)) return js_document_proto_w(ctx, this_val, argc, argv);
    return js_document_write_common(ctx, argc, argv, false);
}

static GCValue js_document_writeln(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (g_tomi_counter > 0) return throw_dom_exception(ctx, "InvalidStateError", "The document cannot be written while a custom element is being created for the parser.");
    if (g_frame_write && g_frame_write_doc == dom_node_of(this_val)) return js_document_proto_wl(ctx, this_val, argc, argv);
    if (!doc_is_streamed(ctx, this_val)) return js_document_proto_wl(ctx, this_val, argc, argv);
    return js_document_write_common(ctx, argc, argv, true);
}

static GCValue js_document_open(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (g_tomi_counter > 0 && argc < 3) return throw_dom_exception(ctx, "InvalidStateError", "The document cannot be written while a custom element is being created for the parser.");
    if (!doc_is_streamed(ctx, this_val)) return js_document_proto_open(ctx, this_val, argc, argv);
    /* (While the page is parsed, or already opened, it is a no-op.) */
    if (!g_page && !g_opened) g_opened = page_stream_open();
    return this_val;
}

/* (what a frame's document.write left of a tag it had not finished: written with the next, or at close) */
static char *g_fw_hold;
static size_t g_fw_hold_n;
static void frame_write_feed(const char *s, size_t n, bool all) {
    size_t tn = g_fw_hold_n + n;
    char *t = (char *)malloc(tn + 1);
    if (!t) return;
    if (g_fw_hold_n) memcpy(t, g_fw_hold, g_fw_hold_n);
    if (n) memcpy(t + g_fw_hold_n, s, n);
    t[tn] = 0;
    free(g_fw_hold);
    g_fw_hold = NULL;
    g_fw_hold_n = 0;
    size_t cut = tn;
    if (!all) {
        for (size_t i = tn; i > 0; i--) {
            if (t[i - 1] == '>') break;
            if (t[i - 1] == '<') { cut = i - 1; break; }
        }
    }
    if (cut < tn) {
        g_fw_hold = (char *)malloc(tn - cut + 1);
        if (g_fw_hold) { memcpy(g_fw_hold, t + cut, tn - cut); g_fw_hold_n = tn - cut; }
    }
    /* (what is written ends at a tag boundary, the rest held back above: parsed now, not when more arrives) */
    if (cut && g_frame_write) { dom_stream_set_eager(html_doc_stream_parser(g_frame_write->doc), true); html_page_stream_feed(g_frame_write, t, cut); }
    free(t);
}
static GCValue js_document_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (g_tomi_counter > 0) return throw_dom_exception(ctx, "InvalidStateError", "The document cannot be written while a custom element is being created for the parser."); if (g_frame_write && g_frame_write_doc == dom_node_of(this_val)) return js_document_proto_close(ctx, this_val, argc, argv);
    if (!doc_is_streamed(ctx, this_val)) return js_document_proto_close(ctx, this_val, argc, argv);
    if (g_opened && g_opened == g_page) {
        HtmlPageStream *ps = g_opened;
        g_opened = NULL;
        html_page_stream_finish(ps, NULL);
        dom_doc_set(ctx, this_val, "readyState", JS_NewString(ctx, "complete"));
    }
    return JS_UNDEFINED;
}

extern GCValue throw_dom_exception(JSContextHandle ctx, const char *name, const char *msg);
extern void frame_api_hold(bool hold);
extern void frame_api_doc_closed(JSContextHandle ctx, NodeId doc);
extern bool mo_any_observing(JSContextHandle ctx);
extern bool mo_child_list_observed(JSContextHandle ctx, GCValue target);
extern void mo_notify_child_list(JSContextHandle ctx, GCValue target, GCValue added, GCValue removed, GCValue prev, GCValue next);

/* A document that isn't a page's (a clone, say): what is written goes into
 * it, its previous content gone at the first write, its scripts not run. */
static struct { NodeId doc; DomStream *st; } g_doc_write;
/* (a frame's document written by another realm (its parent's script, after it loaded): a page stream of the frame's,
 * its scripts run as they are parsed, finished by close; only while no page is being parsed) */
extern JSContextHandle frame_api_ctx_of_doc(NodeId doc, char *base, size_t cap);

extern void html_doc_imply_roots(NodeId doc);
static void doc_write_end(void) {
    if (!g_doc_write.st) return;
    dom_stream_pump(g_doc_write.st, true);
    dom_stream_end(g_doc_write.st);
    html_doc_imply_roots(g_doc_write.doc);
    g_doc_write.st = NULL;
    g_doc_write.doc = DOM_NULL;
}

static GCValue js_document_proto_write(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv, int newline) {
    if (g_tomi_counter > 0) return throw_dom_exception(ctx, "InvalidStateError", "The document cannot be written while a custom element is being created for the parser.");
    NodeId d = dom_node_of(this_val);
    if (!d || dom_kind(d) != DOM_K_DOCUMENT) return JS_ThrowTypeError(ctx, "Illegal invocation");
    if (dom_flags(d) & DOMF_XML_DOCUMENT)
        return throw_dom_exception(ctx, "InvalidStateError", "Only HTML documents support write().");
    /* (a frame's document being written by another realm: its stream, though the page stream is the frame's meanwhile) */
    if (!(g_frame_write && g_frame_write_doc == d) && doc_is_streamed(ctx, this_val))
        return js_document_write_common(ctx, argc, argv, newline != 0);
    if (!(g_frame_write && g_frame_write_doc == d) && !g_frame_write) {
        char fbase[2048];
        JSContextHandle fctx = frame_api_ctx_of_doc(d, fbase, sizeof fbase);
        /* (not while a page of that frame is itself being parsed) */
        if (fctx && (!g_page || g_page->ctx != fctx)) {
            if (g_doc_write.doc == d) { g_doc_write.st ? dom_stream_end(g_doc_write.st) : (void)0; g_doc_write.st = NULL; g_doc_write.doc = DOM_NULL; }
            for (NodeId c = dom_first_child(d), nx; c; c = nx) {
                nx = dom_next_sibling(c);
                if (dom_kind(c) != DOM_K_ELEMENT) dom_detach(c, false);
            }
            g_frame_write = html_page_stream_begin_frame(fctx, fbase);
            if (g_frame_write) g_frame_write_doc = d;
        }
    }
    if (g_frame_write && g_frame_write_doc == d) {
        for (int i = 0; i < argc; i++) {
            size_t n = 0;
            const char *s = JS_ToCStringLen(ctx, &n, argv[i]);
            if (!s) return JS_EXCEPTION;
            frame_write_feed(s, n, false);
        }
        if (newline) frame_write_feed("\n", 1, false);
        return JS_UNDEFINED;
    }
    if (g_doc_write.doc != d) {
        doc_write_end();
        for (NodeId c = dom_first_child(d); c; c = dom_first_child(d)) dom_detach(c, false);
        g_doc_write.doc = d;
        g_doc_write.st = dom_stream_begin(d, d);
    }
    for (int i = 0; i < argc; i++) {
        size_t n = 0;
        const char *s = JS_ToCStringLen(ctx, &n, argv[i]);
        if (!s) return JS_EXCEPTION;
        dom_stream_append(g_doc_write.st, s, n);
    }
    if (newline) dom_stream_append(g_doc_write.st, "\n", 1);
    while (dom_stream_pump(g_doc_write.st, false)) { /* (its scripts aren't run) */ }
    return JS_UNDEFINED;
}

static GCValue js_document_proto_w(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) { return js_document_proto_write(ctx, this_val, argc, argv, 0); }
static GCValue js_document_proto_wl(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) { return js_document_proto_write(ctx, this_val, argc, argv, 1); }

static GCValue js_document_proto_open(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (g_tomi_counter > 0 && argc < 3) return throw_dom_exception(ctx, "InvalidStateError", "The document cannot be written while a custom element is being created for the parser.");
    (void)argc; (void)argv;
    NodeId d = dom_node_of(this_val);
    if (!d || dom_kind(d) != DOM_K_DOCUMENT) return this_val;
    if (dom_flags(d) & DOMF_XML_DOCUMENT)
        return throw_dom_exception(ctx, "InvalidStateError", "Only HTML documents support open().");
    /* (its listeners go: document, elements, window, HTML 8.4.x document open steps) */
    {
        GCValue fn = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberDocOpenClear");
        if (JS_IsFunction(ctx, fn) && JS_IsException(JS_Call(ctx, fn, JS_UNDEFINED, 1, &this_val))) JS_GetException(ctx);
    }
    /* (its content goes now, and a parser is open until close) */
    doc_write_end();
    for (NodeId c = dom_first_child(d); c; c = dom_first_child(d)) dom_detach(c, false);
    g_doc_write.doc = d;
    g_doc_write.st = dom_stream_begin(d, d);
    return this_val;
}

static GCValue js_document_proto_close(JSContextHandle ctx, GCValue this_val, int argc, GCValue *argv) {
    if (g_tomi_counter > 0) return throw_dom_exception(ctx, "InvalidStateError", "The document cannot be written while a custom element is being created for the parser.");
    (void)argc; (void)argv;
    if (g_frame_write && g_frame_write_doc == dom_node_of(this_val)) {
        if (g_fw_hold_n) frame_write_feed("", 0, true);
        HtmlPageStream *ps = g_frame_write;
        g_frame_write = NULL;
        g_frame_write_doc = DOM_NULL;
        html_page_stream_finish(ps, NULL);
        frame_api_doc_closed(ctx, dom_node_of(this_val));
        return JS_UNDEFINED;
    }
    if (g_doc_write.doc == dom_node_of(this_val)) {
        doc_write_end();
        frame_api_doc_closed(ctx, dom_node_of(this_val));
    }
    return JS_UNDEFINED;
}

static void install_document_write(JSContextHandle ctx, GCValue doc) {
    GCValue dc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Document");
    GCValue dp = JS_IsObject(dc) ? JS_GetPropertyStr(ctx, dc, "prototype") : JS_UNDEFINED;
    if (JS_IsObject(dp)) {
        JS_SetPropertyStr(ctx, dp, "write", JS_NewCFunction(ctx, js_document_proto_w, "write", 1));
        JS_SetPropertyStr(ctx, dp, "writeln", JS_NewCFunction(ctx, js_document_proto_wl, "writeln", 1));
        JS_SetPropertyStr(ctx, dp, "open", JS_NewCFunction(ctx, js_document_proto_open, "open", 0));
        JS_SetPropertyStr(ctx, dp, "close", JS_NewCFunction(ctx, js_document_proto_close, "close", 0));
    }
    JS_SetPropertyStr(ctx, doc, "write", JS_NewCFunction(ctx, js_document_write, "write", 1));
    JS_SetPropertyStr(ctx, doc, "writeln", JS_NewCFunction(ctx, js_document_writeln, "writeln", 1));
    JS_SetPropertyStr(ctx, doc, "open", JS_NewCFunction(ctx, js_document_open, "open", 0));
    JS_SetPropertyStr(ctx, doc, "close", JS_NewCFunction(ctx, js_document_close, "close", 0));
    /* (Trusted Types: its sinks wrapped round them, trusted_types.js) */
    GCValue ttw = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "__cyberTTWrapWrite");
    if (JS_IsFunction(ctx, ttw)) { GCValue r = JS_Call(ctx, ttw, JS_UNDEFINED, 0, NULL); if (JS_IsException(r)) JS_GetException(ctx); }
}

static HtmlPageStream *page_stream_begin(JSContextHandle ctx, const char *base_url) {
    GCValue doc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
    HtmlPageStream *ps = (HtmlPageStream *)calloc(1, sizeof(*ps));
    if (!ps) return NULL;
    ps->ctx = ctx;
    if (base_url) snprintf(ps->base_url, sizeof(ps->base_url), "%s", base_url);
    ps->pending = JS_NULL;
    ps->doc = html_doc_stream_begin(ctx, doc);
    if (!ps->doc) { free(ps); return NULL; }
    install_document_write(ctx, doc);
    ps->prev = g_page;
    g_page = ps;
    return ps;
}

HtmlPageStream *html_page_stream_begin(void) {
    if (!SAFE_VALID(g_js_context) || g_page) return NULL;
    import_map_reset();
    return page_stream_begin(g_js_context, NULL);
}

/* A new document in this process: a stream its predecessor left open (a frame
 * navigated away from mid-parse) is over, and would keep this page from
 * streaming. */
void html_page_stream_abandon(void) {
    g_page = NULL;
    late_async_drop();
    g_late_ctx = GC_HANDLE_NULL;
}

/* A frame's page (browser/frame_api.c): parsed into ctx's document, its
 * scripts run in ctx, its URLs resolved against base_url.  It may begin
 * while another page is parsed (that one resumes when this one finishes). */
HtmlPageStream *html_page_stream_begin_frame(JSContextHandle ctx, const char *base_url) {
    if (!SAFE_VALID(ctx)) return NULL;
    HtmlPageStream *ps = page_stream_begin(ctx, base_url);
    if (ps) ps->frame = true;
    return ps;
}

/* An XML page (an XHTML, SVG or XML document): what is fed is kept and
 * parsed whole by html_page_stream_finish, its scripts then run in tree
 * order. */
void html_page_stream_set_xml(HtmlPageStream *ps, const char *mime) {
    if (!ps || ps->doc_ended) return;
    ps->xml = true;
    snprintf(ps->xml_mime, sizeof(ps->xml_mime), "%s", mime);
}

/* The page's bytes come from the network: their encoding is the transport's (header_label, its Content-Type charset),
 * a BOM's, a meta's or an XML declaration's, else inherit's (a same-origin parent's), else UTF-8. */
void html_page_stream_set_bytes(HtmlPageStream *ps, const char *header_label, const char *inherit) {
    if (!ps) return;
    ps->bytes = true;
    snprintf(ps->hdr_label, sizeof ps->hdr_label, "%s", header_label ? header_label : "");
    snprintf(ps->inherit, sizeof ps->inherit, "%s", inherit ? inherit : "");
}

static void page_stream_feed_utf8(HtmlPageStream *ps, const char *data, size_t len) {
    if (!len) return;
    html_doc_stream_append(ps->doc, data, len);
    /* An async script runs when it is ready, at a time of the browser's
     * choosing (HTML 4.12.1.1): one ready as the parser meets it (from the
     * cache, as a site's startup script is on its next page) waits for the
     * end of the chunk being parsed, so the page that chunk has can be shown
     * first; html_page_stream_run_async runs it then.  CYBER_ASYNC_HOLD=0:
     * at once, as the parser meets it. */
    static int hold_env = -1;
    if (hold_env < 0) { const char *e = getenv("CYBER_ASYNC_HOLD"); hold_env = !(e && e[0] == '0'); }
    ps->hold_async = hold_env && !ps->frame;
    page_stream_run(ps, false);
    ps->hold_async = false;
}

void html_page_stream_run_async(HtmlPageStream *ps) {
    if (!ps || ps->doc_ended || ps->xml || !ps->async.head) return;
    page_stream_run(ps, false);
}

/* (the bytes decoded: the encoding settled at the first 1024, or at the end) */
static void page_stream_bytes(HtmlPageStream *ps, const char *data, size_t len, bool last) {
    if (!ps->enc_done) {
        if (len) {
            if (ps->sniff_n + len > ps->sniff_cap) {
                size_t cap = ps->sniff_cap ? ps->sniff_cap : 2048;
                while (cap < ps->sniff_n + len) cap *= 2;
                char *b = (char *)realloc(ps->sniff, cap);
                if (!b) return;
                ps->sniff = b;
                ps->sniff_cap = cap;
            }
            memcpy(ps->sniff + ps->sniff_n, data, len);
            ps->sniff_n += len;
        }
        if (ps->sniff_n < 1024 && !last) return;
        size_t bom = 0;
        bool more = false;
        /* (a head longer than this: settled without the rest) */
        bool fin = last || ps->sniff_n >= 65536;
        const char *enc = html_sniff_encoding(ps->sniff ? ps->sniff : "", ps->sniff_n, ps->hdr_label, ps->inherit, &bom, fin, &more);
        if (more || !enc) return;
        snprintf(ps->enc, sizeof ps->enc, "%s", enc);
        ps->enc_done = true;
        /* (the document's: characterSet) */
        GCValue doc = JS_GetPropertyStr(ps->ctx, JS_GetGlobalObject(ps->ctx), "document");
        if (JS_IsObject(doc)) JS_DefinePropertyValueStr(ps->ctx, doc, "__cyber_charset", JS_NewString(ps->ctx, ps->enc), JS_PROP_CONFIGURABLE);
        char *buf = ps->sniff;
        size_t n = ps->sniff_n;
        ps->sniff = NULL;
        ps->sniff_n = ps->sniff_cap = 0;
        page_stream_bytes(ps, buf ? buf + bom : "", n > bom ? n - bom : 0, last);
        free(buf);
        return;
    }
    if (!charset_decodable(ps->enc)) { page_stream_feed_utf8(ps, data, len); return; }
    /* (one decoder for the whole stream: what a chunk ends in the middle of, ISO-2022-JP's mode too, carried on) */
    if (!ps->decoder) ps->decoder = enc_decoder_new(ps->enc, false);
    if (ps->decoder) {
        size_t dn = 0;
        char *dout = enc_decode_utf8(ps->decoder, (const uint8_t *)data, len, last, true, &dn);
        if (last) { enc_decoder_free(ps->decoder); ps->decoder = NULL; }
        if (dout) { page_stream_feed_utf8(ps, dout, dn); free(dout); }
        return;
    }
    char *in = (char *)data;
    size_t n = len;
    bool own = false;
    if (ps->held_n) {
        in = (char *)malloc(ps->held_n + len + 1);
        if (!in) return;
        memcpy(in, ps->held, ps->held_n);
        if (len) memcpy(in + ps->held_n, data, len);
        n = ps->held_n + len;
        ps->held_n = 0;
        own = true;
    }
    size_t out_n = 0, keep = 0;
    char *out = charset_decode_chunk(ps->enc, in, n, last, &out_n, &keep);
    if (keep && keep <= sizeof ps->held) { memcpy(ps->held, in + n - keep, keep); ps->held_n = keep; }
    if (own) free(in);
    if (out) { page_stream_feed_utf8(ps, out, out_n); free(out); }
}

void html_page_stream_feed(HtmlPageStream *ps, const char *data, size_t len) {
    if (!ps || !len || ps->doc_ended) return;
    if (ps->bytes && !ps->xml) { page_stream_bytes(ps, data, len, false); return; }
    /* (a UTF-8 byte order mark first: the encoding's, not the document's text) */
    if (!ps->fed && len >= 3 && (unsigned char)data[0] == 0xEF && (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF) { data += 3; len -= 3; }
    ps->fed = true;
    if (!len) return;
    if (ps->xml) {
        if (ps->xml_len + len + 1 > ps->xml_cap) {
            size_t cap = ps->xml_cap ? ps->xml_cap : 65536;
            while (cap < ps->xml_len + len + 1) cap *= 2;
            char *b = (char *)realloc(ps->xml_buf, cap);
            if (!b) return;
            ps->xml_buf = b;
            ps->xml_cap = cap;
        }
        memcpy(ps->xml_buf + ps->xml_len, data, len);
        ps->xml_len += len;
        ps->xml_buf[ps->xml_len] = 0;
        return;
    }
    html_doc_stream_append(ps->doc, data, len);
    page_stream_run(ps, false);
}

bool html_page_stream_finish(HtmlPageStream *ps, JsExecResult *out_result) {
    if (!ps) return false;
    JSContextHandle ctx = ps->ctx;
    /* (bytes waiting for their encoding, or half a character: in now) */
    if (ps->bytes && !ps->xml && !ps->doc_ended && (!ps->enc_done || ps->held_n || ps->decoder)) page_stream_bytes(ps, "", 0, true);
    if (ps->decoder) { enc_decoder_free(ps->decoder); ps->decoder = NULL; }
    free(ps->sniff);
    ps->sniff = NULL;
    if (ps->xml) {
        /* (the whole document is parsed first; then from its first script on,
         * the nodes go in one at a time as the XML parser would have put them,
         * with their mutation records, each script running at its end tag) */
        html_doc_stream_xml(ps->doc, ps->xml_buf ? ps->xml_buf : "", ps->xml_len, ps->xml_mime);
        free(ps->xml_buf);
        ps->xml_buf = NULL;
        GCValue doc_js = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
        NodeId doc = dom_node_of(doc_js);
        /* (each node after the first script, and its parent, in tree order) */
        uint32_t n = 0, cap = 0, *nodes = NULL, *parents = NULL, root = dom_slot(doc), pending = 0;
        for (uint32_t s = dom_next_in_subtree(root, root); s; s = dom_next_in_subtree(s, root)) {
            if (!pending) {
                if (g_dom.kind[s] == DOM_K_ELEMENT && !strcmp(dom_local_name(dom_id_of(s)), "script")) pending = s;
                continue;
            }
            if (n == cap) {
                cap = cap ? cap * 2 : 256;
                nodes = (uint32_t *)realloc(nodes, cap * sizeof(uint32_t));
                parents = (uint32_t *)realloc(parents, cap * sizeof(uint32_t));
            }
            nodes[n] = s;
            parents[n++] = g_dom.parent[s];
        }
        frame_api_hold(true);
        for (uint32_t i = n; i-- > 0; ) dom_detach(dom_id_of(nodes[i]), false);
        for (uint32_t i = 0; i < n; i++) {
            /* (past the script's own content: its end tag) */
            if (pending && parents[i] != pending) {
                dispatch_parser_script(ps, dom_js(ctx, dom_id_of(pending)));
                pending = 0;
            }
            NodeId node = dom_id_of(nodes[i]), parent = dom_id_of(parents[i]);
            if (!dom_valid(node) || !dom_valid(parent)) continue;
            dom_attach(parent, node, DOM_NULL);
            if (mo_any_observing(ctx)) {
                GCValue parent_js = dom_js(ctx, parent);
                if (mo_child_list_observed(ctx, parent_js)) {
                    GCValue added = JS_NewArray(ctx);
                    JS_SetPropertyUint32(ctx, added, 0, dom_js(ctx, node));
                    mo_notify_child_list(ctx, parent_js, added, JS_NewArray(ctx),
                                         g_dom.prev[nodes[i]] ? dom_js(ctx, dom_id_of(g_dom.prev[nodes[i]])) : JS_NULL, JS_NULL);
                }
            }
            if (g_dom.kind[nodes[i]] == DOM_K_ELEMENT && !strcmp(dom_local_name(node), "script")) pending = nodes[i];
        }
        if (pending) dispatch_parser_script(ps, dom_js(ctx, dom_id_of(pending)));
        frame_api_hold(false);
        free(nodes);
        free(parents);
    } else {
        page_stream_run(ps, true);
    }
    html_doc_stream_end(ps->doc);
    ps->doc_ended = true;
    drain_dsd_sheets(ctx);
    /* Parsing is over: "interactive", then the deferred scripts in order and
     * the async ones still downloading, before DOMContentLoaded. */
    GCValue doc = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "document");
    dom_doc_set(ctx, doc, "readyState", JS_NewString(ctx, "interactive"));
    while (ps->defer.head) {
        QueuedScript *e = ps->defer.head;
        ps->defer.head = e->next;
        run_ready_async(ps, false);
        { extern double page_load_trace_clock(void); if (!ps->frame && page_load_trace_clock() > 0.0) fprintf(stderr, "[load-trace] %.1f deferred script %.100s\n", page_load_trace_clock(), e->url); }
        run_script(ps, e->script, e->url[0] != '\0');
        gc_value_root(e->script, false);
        free(e);
    }
    ps->defer.tail = NULL;
    extern double page_load_trace_clock(void);
    double lt0_ = page_load_trace_clock();
    {
        static int hold = -1;
        if (hold < 0) hold = getenv("CYBER_ASYNC_HOLDS_DCL") ? 1 : 0;
        if (!ps->frame && !hold) {
            /* (those fetched run now; the rest, still coming, after DOMContentLoaded) */
            run_ready_async(ps, false);
            if (ps->async.head) {
                late_async_drop();
                g_late_ctx = ctx;
                QueuedScript **tail = &g_late_async;
                for (QueuedScript *e = ps->async.head; e; ) {
                    QueuedScript *nx = e->next;
                    if (e->url[0] && dom_fetch_outcome(e->url) == 0) { e->next = NULL; *tail = e; tail = &e->next; }
                    else { run_script(ps, e->script, e->url[0] != '\0'); gc_value_root(e->script, false); free(e); }
                    e = nx;
                }
                ps->async.head = ps->async.tail = NULL;
                g_late_run = ps->run + 1000;
                if (g_late_async) late_async_arm(ctx);
            }
        }
    }
    run_ready_async(ps, true);
    double lt1_ = page_load_trace_clock();
    /* (in real time: DOMContentLoaded next, its microtasks only, as
     * Blink's FinishedParsing does in the parser's own task; due timers after it.
     * YouTube's results page ran ~140 ms of its scheduler's timers here first.
     * CYBER_DCL_PUMP=1: them first, as before) */
    extern bool page_dcl_now(void);
    /* (a frame's too: its document's end ran every realm's due timers inside the parent's appendChild,
     * ~70 ms each of YouTube's two frames, nested in the watch page's script) */
    if (page_dcl_now()) timer_microtask_checkpoint(ctx);
    else js_quickjs_pump_timers_and_jobs();
    if (lt0_ > 0.0) fprintf(stderr, "[load-trace] %.1f after the deferred scripts%s: async ones %.1f ms, timers and jobs %.1f ms\n", lt0_, ps->frame ? " (a frame's)" : " (the page's)", lt1_ - lt0_, page_load_trace_clock() - lt1_);
    if (ps->frame)
        platform_log(LOG_LEVEL_INFO, "frame", "Ran %d frame scripts (%d without an exception) for %s",
                     ps->run, ps->ok, ps->base_url);
    else
        if (!getenv("CYBER_QUIET")) printf("Ran %d page scripts as the page was parsed (%d without an exception)\n", ps->run, ps->ok);
    if (out_result) {
        memset(out_result, 0, sizeof(*out_result));
        out_result->captured_url_count = js_quickjs_get_captured_urls(out_result->captured_urls, JS_MAX_CAPTURED_URLS);
        out_result->status = ps->ok > 0 ? JS_EXEC_SUCCESS : JS_EXEC_ERROR;
    }
    bool ok = ps->ok > 0;
    if (g_page == ps) g_page = ps->prev;
    free(ps);
    return ok;
}

/* Diagnostic and compatibility patches of a loaded external script (most
 * behind CYBER_* switches), applied before it runs. */
static void patch_loaded_script(ScriptInfo *si)
{
    /* Diagnostic: trace the monomer lifecycle state-machine
     * transitions in the desktop_polymer bundle.  CYBER_TRACE_LIFECYCLE=1. */
    if (CYBER_ENV(CYBER_T_LIFECYCLE) && si->content_len > 1000000 &&
        strstr(si->content, "prototype.transition=function(")) {
        StrBuf patched SB_AUTO = sb_from(si->content, si->content_len);
        size_t fpos = sb_find(&patched, "prototype.transition=function(", 0);
        size_t bpos = sb_find_char(&patched, '{', fpos);
        if (fpos != SB_NPOS && bpos != SB_NPOS) {
            const char *inj = "try{console.error('[TR] '+this.state+'->'+arguments[0])}catch(e){}";
            sb_insert(&patched, bpos + 1, inj);
        }
        size_t fpos2 = sb_find(&patched, "prototype.parkOrScheduleJob=function(", 0);
        size_t bpos2 = fpos2 == SB_NPOS ? fpos2 : sb_find_char(&patched, '{', fpos2);
        if (fpos2 != SB_NPOS && bpos2 != SB_NPOS) {
            const char *inj2 = "try{var s$=arguments[2];if(s$&&(''+s$).indexOf('eoir')>=0){window.__eoirC=(window.__eoirC||0)+1;if(window.__eoirC<4||window.__eoirC===1000)console.error('[PARK-EOIR #'+window.__eoirC+'] V.name='+(arguments[0]&&arguments[0].name)+' V.body='+(''+arguments[0]).slice(0,60)+' al=='+(typeof appLoad)+' al===sal:'+(typeof appLoad!=='undefined'&&typeof scheduleAppLoad!=='undefined'?appLoad===scheduleAppLoad:'?')+' '+(((new Error('x')).stack||'').split(String.fromCharCode(10)).slice(1,6).join(' <- ')))}else console.error('[PARK] sig='+s$+' prio='+arguments[1])}catch(e){}";
            sb_insert(&patched, bpos2 + 1, inj2);
        }
        /* Log when the lifecycle jobSet resolves (init completes).
         * The call sits in expression position (after &&), so wrap
         * it in a comma expression rather than inserting a stmt. */
        const char *res_anchor = ".completedResolver.resolve()";
        size_t fpos3 = sb_find(&patched, res_anchor, 0);
        if (fpos3 != SB_NPOS) {
            /* Back up over the receiver identifier (minified name
             * shifts between fetches) and wrap the whole call in a
             * comma expression — valid in the && chain it sits in. */
            size_t id_start = fpos3;
            while (id_start > 0 && (isalnum((unsigned char)patched.data[id_start-1]) ||
                   patched.data[id_start-1]=='_' || patched.data[id_start-1]=='$'))
                id_start--;
            StrBuf recv SB_AUTO = sb_substr(&patched, id_start, fpos3 - id_start);
            StrBuf call SB_AUTO = sb_join(recv.data, res_anchor, NULL);
            StrBuf wrapped SB_AUTO = sb_join("(console.error('[JOBSET] resolved'),", call.data, ")", NULL);
            sb_replace(&patched, id_start, call.len, wrapped.data);
        }
        /* Log a jobSet payload job that throws (which would leave the
         * jobSet's completedResolver permanently unresolved). */
        size_t fpos4 = sb_find(&patched, "function(){J.payload$jscomp$20.job();", 0);
        if (fpos4 != SB_NPOS) {
            /* Find the jobSet `this` capture by locating the receiver
             * of .scheduledPayloads[ after the wrapper start. */
            StrBuf js_this SB_AUTO = sb_from_cstr("y");
            size_t sp = sb_find(&patched, ".scheduledPayloads[", fpos4);
            if (sp != SB_NPOS) {
                size_t id_start = sp;
                while (id_start > 0 && (isalnum((unsigned char)patched.data[id_start-1]) ||
                       patched.data[id_start-1]=='_' || patched.data[id_start-1]=='$'))
                    id_start--;
                sb_free(&js_this);
                js_this = sb_substr(&patched, id_start, sp - id_start);
            }
            StrBuf to4 SB_AUTO = sb_join("function(){console.error('[JOBSET-JOB-RUN] i='+J.i$jscomp$549+' n='+",
                js_this.data, ".scheduledPayloads.length);try{J.payload$jscomp$20.job()}catch(e$jscomp$1){console.error('[JOBSET-ERR] '+(e$jscomp$1&&e$jscomp$1.message)+' | '+((e$jscomp$1&&e$jscomp$1.stack)||'').split(String.fromCharCode(10))[0]);throw e$jscomp$1};", NULL);
            const char *from4 = "function(){J.payload$jscomp$20.job();";
            sb_replace(&patched, fpos4, strlen(from4), to4.data);
        }
        /* Trace gkY cancel/flushJobs — a cancel would explain jobSet
         * payload jobs never running. */
        size_t fpos6 = sb_find(&patched, "prototype.cancel=function(){for(var ", 0);
        if (fpos6 != SB_NPOS) {
            size_t b6 = sb_find_char(&patched, '{', fpos6 + 10);
            if (b6 != SB_NPOS)
                sb_insert(&patched, b6 + 1, "try{console.error('[JOBSET-CANCEL]')}catch(e){}");
        }
        size_t fpos7 = sb_find(&patched, "prototype.flushJobs=function(){", 0);
        if (fpos7 != SB_NPOS) {
            size_t b7 = sb_find_char(&patched, '{', fpos7);
            if (b7 != SB_NPOS)
                sb_insert(&patched, b7 + 1, "try{console.error('[JOBSET-FLUSH]')}catch(e){}");
        }
        /* Log each jobSet payload's scheduled priority. */
        size_t fpos8 = sb_find(&patched, "this.scheduler.addJob(Q,i1A(this,V.payload$jscomp$20))", 0);
        if (fpos8 != SB_NPOS) {
            const char *a8 = "this.scheduler.addJob(Q,i1A(this,V.payload$jscomp$20))";
            StrBuf r8 SB_AUTO = sb_join("(console.error('[JOBSET-ADD] i='+V.i$jscomp$549+' prio='+i1A(this,V.payload$jscomp$20)),", a8, ")", NULL);
            sb_replace(&patched, fpos8, strlen(a8), r8.data);
        }
        /* Trace jK.addJob: does the jobSet scheduler delegate to a
         * registered service or run synchronously? */
        size_t fpos5 = sb_find(&patched, "jK.prototype.addJob=function(V,y,Q){", 0);
        if (fpos5 != SB_NPOS) {
            const char *from5 = "jK.prototype.addJob=function(V,y,Q){";
            const char *to5 = "jK.prototype.addJob=function(V,y,Q){try{console.error('[JK-ADDJOB] prio='+y)}catch(e){}try{";
            sb_replace(&patched, fpos5, strlen(from5), to5);
            const char *tail5 = "Q===void 0?(V(),NaN):_.Mk(V,Q||0)}";
            size_t tpos5 = sb_find(&patched, tail5, fpos5);
            if (tpos5 != SB_NPOS) {
                sb_replace(&patched, tpos5, strlen(tail5), "Q===void 0?(V(),NaN):_.Mk(V,Q||0)}catch(e$2){console.error('[JK-ADDJOB-ERR] '+(e$2&&e$2.message)+' | '+((e$2&&e$2.stack)||'').split(String.fromCharCode(10))[0]);throw e$2}}");
            }
        }
        /* Trace the initial-data consumption (SDs) and ytd-app's
         * updatePageData (which fires the 'cr' signal). */
        size_t fpos9 = sb_find(&patched, "SDs=function(V,y){", 0);
        if (fpos9 != SB_NPOS) {
            size_t b9 = sb_find_char(&patched, '{', fpos9);
            if (b9 != SB_NPOS)
                sb_insert(&patched, b9 + 1, "try{console.error('[SDS] initial data consumed')}catch(e){}");
        }
        size_t fposRM = sb_find(&patched, "RM=function(V,y){", 0);
        if (fposRM != SB_NPOS) {
            size_t brm = sb_find_char(&patched, '{', fposRM);
            if (brm != SB_NPOS)
                sb_insert(&patched, brm + 1, "try{console.error('[RM] run root.loadData='+(V&&V.root&&typeof V.root.loadData))}catch(e){}");
        }
        size_t fpos10 = sb_find(&patched, ".updatePageData=function(V){", 0);
        if (fpos10 != SB_NPOS) {
            size_t b10 = sb_find_char(&patched, '{', fpos10);
            if (b10 != SB_NPOS)
                sb_insert(&patched, b10 + 1, "try{console.error('[UPD] updatePageData called page='+(V&&V.page)+' keys='+(V?Object.keys(V).slice(0,10).join(','):'null')+' pdu='+typeof this.performDataUpdate)}catch(e){}");
        }
        size_t fposJ = sb_find(&patched, ".updatePageDataJobId=_.MQ(_.Jv,J)", 0);
        if (fposJ != SB_NPOS) {
            const char *aJ = ".updatePageDataJobId=_.MQ(_.Jv,J)";
            sb_replace(&patched, fposJ, strlen(aJ), ".updatePageDataJobId=(console.error('[UPDJ] scheduling J'),_.MQ(_.Jv,J))");
        }
        /* Trace the deferred J body (performDataUpdate + cr fire). */
        size_t fposJB = sb_find(&patched, "var J=function(){V.filler?y.performDataUpdate(V,Q):zUD(", 0);
        if (fposJB != SB_NPOS) {
            size_t bJB = sb_find_char(&patched, '{', fposJB);
            if (bJB != SB_NPOS)
                sb_insert(&patched, bJB + 1, "try{console.error('[J] running page='+(V&&V.page))}catch(e){}");
        }
        /* Trace fireEvent detail integrity. */
        size_t fposFE = sb_find(&patched, "V=new CustomEvent(V,{bubbles:!0,cancelable:!1,composed:!0,detail:y});this.dispatchEvent(V)", 0);
        if (fposFE != SB_NPOS) {
            const char *aFE = "V=new CustomEvent(V,{bubbles:!0,cancelable:!1,composed:!0,detail:y});this.dispatchEvent(V)";
            const char *rFE = "V=new CustomEvent(V,{bubbles:!0,cancelable:!1,composed:!0,detail:y});console.error('[FE] fireEvent type='+V.type+' yType='+typeof y+' yStr='+(function(){try{return JSON.stringify(y).slice(0,80)}catch(e){return 'err:'+e.message}})());this.dispatchEvent(V)";
            sb_replace(&patched, fposFE, strlen(aFE), rFE);
        }
        size_t fposPDU = sb_find(&patched, "performDataUpdate=function(V,y){", 0);
        if (fposPDU != SB_NPOS) {
            size_t bpdu = sb_find_char(&patched, '{', fposPDU);
            if (bpdu != SB_NPOS)
                sb_insert(&patched, bpdu + 1, "try{console.error('[PDU] performDataUpdate')}catch(e){}");
        }
        /* Trace zUD invoking the deferred performDataUpdate fn. */
        size_t fposZ = sb_find(&patched, "try{_.Kp(\"fr_s\"),V()}catch(y){_.NR(y)}", 0);
        if (fposZ != SB_NPOS) {
            const char *aZ = "try{_.Kp(\"fr_s\"),V()}catch(y){_.NR(y)}";
            const char *rZ = "try{_.Kp(\"fr_s\");console.error('[ZUD] invoking fn');V()}catch(y){console.error('[ZUD] fn caught: '+(y&&y.message)+' (skipping NR)')}";
            sb_replace(&patched, fposZ, strlen(aZ), rZ);
        }
        size_t fpos11 = sb_find(&patched, "processSignal(\"cr\")", 0);
        if (fpos11 != SB_NPOS) {
            /* Back up over the receiver identifier (e.g. `t.`) and wrap
             * the WHOLE call in a comma expression — inserting before
             * `processSignal` alone would produce `t.console.error(...)`,
             * which throws (t.console is undefined) and aborts the
             * updatePageData continuation before "cr" fires. */
            size_t id_start = fpos11;
            while (id_start > 0 && (isalnum((unsigned char)patched.data[id_start-1]) ||
                   patched.data[id_start-1]=='_' || patched.data[id_start-1]=='$' ||
                   patched.data[id_start-1]=='.'))
                id_start--;
            StrBuf recv SB_AUTO = sb_substr(&patched, id_start, fpos11 - id_start);
            StrBuf call SB_AUTO = sb_join(recv.data, "processSignal(\"cr\")", NULL);
            StrBuf wrapped SB_AUTO = sb_join("(console.error('[CR] firing cr'),", call.data, ")", NULL);
            sb_replace(&patched, id_start, call.len, wrapped.data);
        }
        /* Guard the MiniplayerService PIP check: our DI does not inject
         * pipController, so `this.pipController.pictureInPictureSupported()`
         * throws mid-performDataUpdate and aborts the "cr" signal (which
         * gates the whole "rendered" transition and the metadata commit).
         * Returning false (no PIP support) is correct here. */
        size_t fposB3 = sb_find(&patched, "_.L.updateComputedBadges=function(V,y,Q){var v=this,J;", 0);
        if (fposB3 != SB_NPOS) {
            const char *aB3 = "_.L.updateComputedBadges=function(V,y,Q){var v=this,J;";
            const char *rB3 = "_.L.updateComputedBadges=function(V,y,Q){console.error('[UCB] V='+typeof V+' isArr='+Array.isArray(V)+' filter='+typeof (V&&V.filter)+' this='+(this&&this.hostElement&&this.hostElement.tagName));var v=this,J;";
            sb_replace(&patched, fposB3, strlen(aB3), rB3);
        }
        size_t fposPip = sb_find(&patched, "im.prototype.pictureInPictureSupported=function(){return this.pipController.pictureInPictureSupported()}", 0);
        if (fposPip != SB_NPOS) {
            const char *aP = "im.prototype.pictureInPictureSupported=function(){return this.pipController.pictureInPictureSupported()}";
            const char *rP = "im.prototype.pictureInPictureSupported=function(){return this.pipController?this.pipController.pictureInPictureSupported():false}";
            sb_replace(&patched, fposPip, strlen(aP), rP);
            fprintf(stderr, "[LC-PATCH] pipController guard injected\n");
        }
        /* Trace the J continuation: does it reach the cr fire? */
        size_t fposCR2 = sb_find(&patched, "var t=_.n_();_.Sy(t,\"cr\")||t.processSignal(\"cr\");v()", 0);
        if (fposCR2 != SB_NPOS) {
            const char *aC = "var t=_.n_();_.Sy(t,\"cr\")||t.processSignal(\"cr\");v()";
            const char *rC = "console.error('[CR2] J-continuation filler='+V.filler);var t=_.n_();console.error('[CR2] Sy(cr)='+_.Sy(t,\"cr\"));_.Sy(t,\"cr\")||t.processSignal(\"cr\");console.error('[CR2] cr fired');v()";
            sb_replace(&patched, fposCR2, strlen(aC), rC);
        }
        /* Guard badge-observer calls that run with a wrong `this` (the
         * monomer fires some Polymer property observers on the host
         * element instead of the controller, so `this.updateComputedBadges`
         * is undefined and throws mid-performDataUpdate, aborting "cr"). */
        size_t fposB1 = sb_find(&patched, "this.updateComputedBadges(this.badges,this.topStandaloneBadge)", 0);
        if (fposB1 != SB_NPOS) {
            const char *aB = "this.updateComputedBadges(this.badges,this.topStandaloneBadge)";
            const char *rB = "this.updateComputedBadges&&this.updateComputedBadges(this.badges,this.topStandaloneBadge)";
            size_t p = fposB1;
            while (p != SB_NPOS) {
                sb_replace(&patched, p, strlen(aB), rB);
                p = sb_find(&patched, aB, p + strlen(rB));
            }
        }
        size_t fposB2 = sb_find(&patched, "this.updateComputedBadges(this.badges,this.topStandaloneBadge,this.bottomStandaloneBadge)", 0);
        if (fposB2 != SB_NPOS) {
            const char *aB2 = "this.updateComputedBadges(this.badges,this.topStandaloneBadge,this.bottomStandaloneBadge)";
            const char *rB2 = "this.updateComputedBadges&&this.updateComputedBadges(this.badges,this.topStandaloneBadge,this.bottomStandaloneBadge)";
            size_t p2 = fposB2;
            while (p2 != SB_NPOS) {
                sb_replace(&patched, p2, strlen(aB2), rB2);
                p2 = sb_find(&patched, aB2, p2 + strlen(rB2));
            }
        }
        size_t fpos12 = sb_find(&patched, "onYtPageManagerAttached=function(V){", 0);
        if (fpos12 != SB_NPOS) {
            size_t b12 = sb_find_char(&patched, '{', fpos12);
            if (b12 != SB_NPOS)
                sb_insert(&patched, b12 + 1, "try{var g$=_.gU(V);console.error('[PMA] onYtPageManagerAttached gU='+(g$&&g$.tagName)+' id='+(g$&&g$.id)+' target='+(V&&V.target&&V.target.tagName))}catch(e){console.error('[PMA] err '+e.message)}");
        }
        size_t fpos12b = sb_find(&patched, "this.pageManagerAttachedPromise.resolve()", 0);
        if (fpos12b != SB_NPOS) {
            sb_replace(&patched, fpos12b, strlen("this.pageManagerAttachedPromise.resolve()"), "(console.error('[PMA-RESOLVE] typeof='+typeof this.pageManagerAttachedPromise),this.pageManagerAttachedPromise.resolve())");
        }
        /* Trace the page-data-fetched handler (leads to updatePageData). */
        size_t fpos14 = sb_find(&patched, "onYtPageDataFetched=function(V,y){", 0);
        if (fpos14 != SB_NPOS) {
            size_t b14 = sb_find_char(&patched, '{', fpos14);
            if (b14 != SB_NPOS)
                sb_insert(&patched, b14 + 1, "try{console.error('[PDF] onYtPageDataFetched y='+(y?Object.keys(y).slice(0,6).join(','):'null')+' pd='+(y&&y.pageData?'y':'n'))}catch(e){}");
        }
        size_t fposPPD = sb_find(&patched, "publishPageData=function(V){", 0);
        if (fposPPD != SB_NPOS) {
            size_t bppd = sb_find_char(&patched, '{', fposPPD);
            if (bppd != SB_NPOS)
                sb_insert(&patched, bppd + 1, "try{var lit$={pageData:V};var d$=Object.getOwnPropertyDescriptor(lit$,'pageData');console.error('[PPD] page='+(V&&V.page)+' keys='+Object.keys(lit$).length+' desc='+JSON.stringify(d$&&{e:d$.enumerable,w:d$.writable,c:d$.configurable})+' vKeys='+(V?Object.keys(V).length:'-'))}catch(e){}");
        }
        /* Trace loadData's deferred navigation callback. */
        size_t fpos15 = sb_find(&patched, "this.loadDepsPromise.then(function(){", 0);
        if (fpos15 != SB_NPOS) {
            size_t b15 = sb_find_char(&patched, '{', fpos15);
            if (b15 != SB_NPOS)
                sb_insert(&patched, b15 + 1, "try{console.error('[LDD] loadDeps then runs')}catch(e){}");
        }
        size_t fpos16 = sb_find(&patched, ".loadData=function(V){var y=this;", 0);
        if (fpos16 != SB_NPOS) {
            const char *a16 = ".loadData=function(V){var y=this;";
            StrBuf r16 SB_AUTO = sb_join(a16, "try{console.error('[LD] loadData entry deps='+(this.loadDepsPromise?'y':'n'))}catch(e){}", NULL);
            sb_replace(&patched, fpos16, strlen(a16), r16.data);
        }
        /* Trace the _.mm custom-promise async pump: EQY schedules,
         * UR$ drains via a native Promise job. */
        size_t fpos17 = sb_find(&patched, "EQY=function(V){V.executing_||(V.executing_=!0,_.WV(", 0);
        if (fpos17 != SB_NPOS) {
            size_t b17 = sb_find_char(&patched, '{', fpos17);
            if (b17 != SB_NPOS)
                sb_insert(&patched, b17 + 1, "try{window.__eqy=(window.__eqy||0)+1;if(window.__eqy<6)console.error('[EQY] schedule')}catch(e){}");
        }
        size_t fpos18 = sb_find(&patched, "UR$=function(){for(var V;V=AvU.remove();)", 0);
        if (fpos18 != SB_NPOS) {
            size_t b18 = sb_find_char(&patched, '{', fpos18);
            if (b18 != SB_NPOS)
                sb_insert(&patched, b18 + 1, "try{window.__ur=(window.__ur||0)+1;if(window.__ur<6)console.error('[UR] drain')}catch(e){}");
        }
        /* Trace _.mm callback invocation. */
        size_t fpos19 = sb_find(&patched, "nQN=function(V,y,Q){y==2?V.JSC$9850_onFulfilled.call(V.context,Q)", 0);
        if (fpos19 != SB_NPOS) {
            size_t b19 = sb_find_char(&patched, '{', fpos19);
            if (b19 != SB_NPOS)
                sb_insert(&patched, b19 + 1, "try{window.__nqn=(window.__nqn||0)+1;if(window.__nqn<15)console.error('[NQN] state='+y)}catch(e){}");
        }
        /* Trace _.bQ event dispatches named 'attached'. */
        size_t fpos13 = sb_find(&patched, "bQ=function(V,y,Q,v){", 0);
        if (fpos13 != SB_NPOS) {
            size_t b13 = sb_find_char(&patched, '{', fpos13);
            if (b13 != SB_NPOS)
                sb_insert(&patched, b13 + 1, "try{if(y==='attached'){window.__bqa=(window.__bqa||0)+1;if(window.__bqa<8)console.error('[BQ] attached fired on '+(V&&V.tagName))}}catch(e){}");
        }
        if (patched.len != si->content_len) {
            char *nd = (char *)malloc(patched.len + 1);
            if (nd) {
                memcpy(nd, patched.data, patched.len);
                nd[patched.len] = '\0';
                si->content = nd;
                si->content_len = patched.len;
                fprintf(stderr, "[LC-PATCH] transition trace injected\n");
            }
        }
    }
    /* Log when the scheduler's O() executor runs jobs and when the
     * web-animations polyfill's RAF queue schedules/runs its driver. */
    if (CYBER_ENV(CYBER_T_LIFECYCLE) && si->content_len > 1000 &&
        strstr(si->content, "m.length==0&&e(d);m.push([C,q]);return C")) {
        StrBuf patched SB_AUTO = sb_from(si->content, si->content_len);
        const char *from = "m.length==0&&e(d);m.push([C,q]);return C";
        const char *to = "if(m.length==0){console.error('[WADRV] schedule driver');e(d)}m.push([C,q]);return C";
        size_t pos = sb_find(&patched, from, 0);
        if (pos != SB_NPOS) {
            sb_replace(&patched, pos, strlen(from), to);
        }
        const char *fromD = "function d(q){var C=m;m=[];";
        const char *toD = "function d(q){console.error('[WADRV] driver runs qlen='+m.length);var C=m;m=[];";
        size_t posD = sb_find(&patched, fromD, 0);
        if (posD != SB_NPOS) {
            sb_replace(&patched, posD, strlen(fromD), toD);
        }
        if (patched.len != si->content_len) {
            char *nd = (char *)malloc(patched.len + 1);
            if (nd) {
                memcpy(nd, patched.data, patched.len);
                nd[patched.len] = '\0';
                si->content = nd;
                si->content_len = patched.len;
                fprintf(stderr, "[LC-PATCH] wa-driver trace injected\n");
            }
        }
    }
    /* Log jobs that error inside the scheduler's O() executor so we can
     * see which scheduled job hangs the lifecycle jobSet. */
    if (CYBER_ENV(CYBER_T_LIFECYCLE) && si->content_len > 1000 &&
        strstr(si->content, "function O(a){try{a()}catch(b){T(b)}}")) {
        StrBuf patched SB_AUTO = sb_from(si->content, si->content_len);
        const char *from = "function O(a){try{a()}catch(b){T(b)}}";
        const char *to = "function O(a){try{if(!window.__schedRun)window.__schedRun=1;window.__schedRunCount=(window.__schedRunCount||0)+1;if(window.__schedRunCount<20||window.__schedRunCount%500===0)console.error('[SCHED-RUN #'+window.__schedRunCount+']');a()}catch(b){console.error('[SCHED-JOB-ERR] '+(b&&b.message)+' | '+((b&&b.stack)||'').split(String.fromCharCode(10))[0]);T(b)}}";
        size_t pos = sb_find(&patched, from, 0);
        if (pos != SB_NPOS) {
            sb_replace(&patched, pos, strlen(from), to);
        }
        /* Trace who keeps re-queueing scheduleAppLoad (the eoir park
         * flood that starves priority-0 lifecycle jobs). */
        const char *fromP = "function P(a,b,c,d){++a.F;";
        const char *toP = "function P(a,b,c,d){try{if(b&&b.name==='scheduleAppLoad'){window.__salC=(window.__salC||0)+1;if(window.__salC<4)console.error('[ADD-SAL] prio='+c+' body='+(''+b).slice(0,90)+' STACK '+((new Error()).stack||'').split(String.fromCharCode(10)).slice(1,7).join(' <- '))}}catch(e){}++a.F;";
        size_t posP = sb_find(&patched, fromP, 0);
        if (posP != SB_NPOS) {
            sb_replace(&patched, posP, strlen(fromP), toP);
        }
        /* Trace prio-2 job adds (updatePageData's deferred J). */
        const char *fromP2 = "var e=a.F;a.h[e]=b;a.l&&!d?a.v.push({id:e,priority:c}):(a.i[c].push(e),";
        const char *toP2 = "var e=a.F;a.h[e]=b;try{if(c===2)console.error('[SCHED-P2] add id='+e)}catch(e$7){}a.l&&!d?a.v.push({id:e,priority:c}):(a.i[c].push(e),";
        size_t posP2 = sb_find(&patched, fromP2, 0);
        if (posP2 != SB_NPOS) {
            sb_replace(&patched, posP2, strlen(fromP2), toP2);
        }
        /* Trace V drains when queue 2 is non-empty. */
        const char *fromV = "function V(a,b,c){a.C&&a.m===4&&a.g||R(a);";
        const char *toV = "function V(a,b,c){try{if(a.i[2].length>0)console.error('[SCHED-V] q2='+a.i[2].length+' q3='+a.i[3].length+' m='+a.m)}catch(e$8){}a.C&&a.m===4&&a.g||R(a);";
        size_t posV = sb_find(&patched, fromV, 0);
        if (posV != SB_NPOS) {
            sb_replace(&patched, posV, strlen(fromV), toV);
        }
        /* Trace the RAF/timeout callbacks that reset the pump handle. */
        const char *fromT = "g.T=function(a){this.C=!0;";
        const char *toT = "g.T=function(a){window.__tCnt=(window.__tCnt||0)+1;if(window.__tCnt<10)console.error('[SCHED-CB] T(RAF) g='+this.g);this.C=!0;";
        size_t posT = sb_find(&patched, fromT, 0);
        if (posT != SB_NPOS) {
            sb_replace(&patched, posT, strlen(fromT), toT);
        }
        const char *fromUU = "g.U=function(){V(this)}";
        const char *toUU = "g.U=function(){window.__u2Cnt=(window.__u2Cnt||0)+1;if(window.__u2Cnt<10)console.error('[SCHED-CB] U(timeout) g='+this.g);V(this)}";
        size_t posUU = sb_find(&patched, fromUU, 0);
        if (posUU != SB_NPOS) {
            sb_replace(&patched, posUU, strlen(fromUU), toUU);
        }
        const char *fromU = "function U(a){for(var b=r(J),c=b.next();!c.done;c=b.next())if(a.i[c.value].length)return!0;return!1}";
        const char *toU = "function U(a){var rr=(function(){for(var b=r(J),c=b.next();!c.done;c=b.next())if(a.i[c.value].length)return!0;return!1})();window.__uCnt=(window.__uCnt||0)+1;if(window.__uCnt<25||window.__uCnt%200===0)console.error('[SCHED-U] ret='+rr+' g='+a.g+' m='+a.m);return rr}";
        size_t posU = sb_find(&patched, fromU, 0);
        if (posU != SB_NPOS) {
            sb_replace(&patched, posU, strlen(fromU), toU);
        }
        const char *fromSt = "g.start=function(){this.D=!1;if(this.g===0)switch(this.m=Q(this),this.m){";
        const char *toSt = "g.start=function(){window.__stCnt=(window.__stCnt||0)+1;if(window.__stCnt<25||window.__stCnt%200===0)console.error('[SCHED-START] g='+this.g+' m0='+this.m);this.D=!1;if(this.g===0)switch(this.m=Q(this),this.m){";
        size_t posSt = sb_find(&patched, fromSt, 0);
        if (posSt != SB_NPOS) {
            sb_replace(&patched, posSt, strlen(fromSt), toSt);
        }
        const char *fromRaf = "case 3:this.g=window.requestAnimationFrame(this.M);break;";
        const char *toRaf = "case 3:this.g=(console.error('[SCHED-ARM] raf m='+this.m),window.requestAnimationFrame(this.M));console.error('[SCHED-ARMED] id='+this.g);break;";
        size_t posRaf = sb_find(&patched, fromRaf, 0);
        if (posRaf != SB_NPOS) {
            sb_replace(&patched, posRaf, strlen(fromRaf), toRaf);
        }
        /* Trace queue-0 state: pushes and drain opportunities. */
        const char *fromQ = "function Q(a){if(a.i[8].length){if(a.C)return 4;if(!document.hidden&&a.B)return 3}for(var b=5;b>=a.j;b--)if(a.i[b].length>0)return b>0?!document.hidden&&a.B?3:2:1;return 0}";
        const char *toQ = "function Q(a){var r=(function(){if(a.i[8].length){if(a.C)return 4;if(!document.hidden&&a.B)return 3}for(var b=5;b>=a.j;b--)if(a.i[b].length>0)return b>0?!document.hidden&&a.B?3:2:1;return 0})();if(a.i[0].length>0){window.__q0c=(window.__q0c||0)+1;if(window.__q0c<30)console.error('[SCHED-Q] ret='+r+' q0='+a.i[0].length+' q8='+(a.i[8]&&a.i[8].length)+' C='+a.C+' G='+a.G+' m='+a.m)}return r}";
        size_t posQ = sb_find(&patched, fromQ, 0);
        if (posQ != SB_NPOS) {
            sb_replace(&patched, posQ, strlen(fromQ), toQ);
        }
        if (patched.len != si->content_len) {
            char *nd = (char *)malloc(patched.len + 1);
            if (nd) {
                memcpy(nd, patched.data, patched.len);
                nd[patched.len] = '\0';
                si->content = nd;
                si->content_len = patched.len;
                fprintf(stderr, "[LC-PATCH] sched-job-err trace injected\n");
            }
        }
    }
    /* DIAGNOSTIC: force the lifecycle init to skip the jobSet wait, to
     * test whether the "rendering" phase (and metadata) runs once the
     * jobSet hang is bypassed.  CYBER_FORCE_RENDER=1. */
    if (cyber_getenv("CYBER_FORCE_RENDER") && si->content_len > 1000000 &&
        strstr(si->content, ".jobSet?v.yield(y.jobSet.completedResolver.promise,4):v.jumpTo(4)")) {
        StrBuf patched SB_AUTO = sb_from(si->content, si->content_len);
        const char *from = ".jobSet?v.yield(y.jobSet.completedResolver.promise,4):v.jumpTo(4)";
        const char *to = ".jobSet?v.jumpTo(4):v.jumpTo(4)";
        size_t pos = sb_find(&patched, from, 0);
        if (pos != SB_NPOS) {
            sb_replace(&patched, pos, strlen(from), to);
            char *nd = (char *)malloc(patched.len + 1);
            if (nd) {
                memcpy(nd, patched.data, patched.len);
                nd[patched.len] = '\0';
                si->content = nd;
                si->content_len = patched.len;
                fprintf(stderr, "[LC-PATCH] force-render (skip jobSet wait) injected\n");
            }
        }
    }
}

bool html_execute_page_scripts(const char *html, JsExecResult *out_result) {
    if (!html || !out_result) return false;
    memset(out_result, 0, sizeof(JsExecResult));
    
    static ScriptInfo scripts[MAX_SCRIPTS];   /* (64 of them with their URLs: too much for the stack) */
    memset(scripts, 0, sizeof(scripts));
    int script_count = 0;
    {
        CP_SCOPE("extract-scripts");
        script_count = extract_scripts_in_order(html, scripts, MAX_SCRIPTS);
    }
    if (script_count == 0) {
        LOG_ERROR("No scripts found in HTML");
        return false;
    }
    
    LOG_INFO("Found %d scripts to execute", script_count);
    
    // External scripts up to ~64 MiB are now safe to fetch.  The parser
    // nesting-state buffer has been moved from the C stack to the GC heap,
    // and cb_harness.exe is linked with a 64 MiB C stack, so large
    // ~10 MiB application bundles no longer overflow during JS_Eval.
    const size_t MAX_EXTERNAL_SCRIPT_SIZE = 64 * 1024 * 1024;
    
    // Fetch external scripts (skipped when MAX_EXTERNAL_SCRIPT_SIZE == 0)
    if (MAX_EXTERNAL_SCRIPT_SIZE == 0) {
        LOG_INFO("Skipping external script fetches (MAX_EXTERNAL_SCRIPT_SIZE == 0)");
    }
    /* Start every external fetch now so the downloads overlap (they are
     * still consumed, and executed, in document order).  Stylesheets go
     * first: the first layout needs all of them. */
    prefetch_stylesheet_links(html);
    if (MAX_EXTERNAL_SCRIPT_SIZE != 0) {
        for (int i = 0; i < script_count; i++)
            if (scripts[i].type == SCRIPT_TYPE_EXTERNAL && scripts[i].url[0] &&
                !is_unsafe_external_script(scripts[i].url))
                dom_fetch_prefetch(scripts[i].url);
    }
    for (int i = 0; i < script_count; i++) {
        if (scripts[i].type == SCRIPT_TYPE_EXTERNAL) {
            if (MAX_EXTERNAL_SCRIPT_SIZE == 0) {
                scripts[i].url[0] = '\0';
                continue;
            }

            /* Skip known-unsafe / unnecessarily large bundles before fetching. */
            if (is_unsafe_external_script(scripts[i].url)) {
                LOG_WARN("Skipping unsafe external script [%d]: %.200s",
                         scripts[i].parse_order, scripts[i].url);
                scripts[i].url[0] = '\0';
                continue;
            }

            HttpBuffer buffer = {0};
            char error[256] = {0};
            LOG_INFO("Fetching external script [%d]: %.80s",
                     scripts[i].parse_order, scripts[i].url);
            fprintf(stderr, "[html_extract] FETCH external script [%d]: %.200s\n",
                    scripts[i].parse_order, scripts[i].url);
            fflush(stderr);

            bool result = false;
            {
                CP_SCOPE_CAT("fetch-external-script", "net");
                result = dom_fetch_script(scripts[i].url, &buffer, error, sizeof(error));
            }
            fprintf(stderr, "[html_extract] FETCH external script [%d] result=%s size=%zu\n",
                    scripts[i].parse_order, result ? "ok" : "fail", result ? buffer.size : 0);
            fflush(stderr);
            if (result && buffer.data && buffer.size > 0) {
                const char *content = buffer.data;
                while (*content && (isspace((unsigned char)*content) ||
                       (unsigned char)*content == 0xEF ||
                       (unsigned char)*content == 0xBB ||
                       (unsigned char)*content == 0xBF)) {
                    content++;
                }

                bool is_html = (strncasecmp(content, "<!doctype", 9) == 0 ||
                               strncasecmp(content, "<html", 5) == 0 ||
                               strncasecmp(content, "<?xml", 5) == 0);

                if (is_html) {
                    LOG_WARN("Script [%d] is HTML not JS, skipping", scripts[i].parse_order);
                    http_free_buffer(&buffer);
                    scripts[i].url[0] = '\0';
                } else if (buffer.size > MAX_EXTERNAL_SCRIPT_SIZE) {
                    LOG_WARN("Script [%d] is %zu bytes, skipping external script execution",
                             scripts[i].parse_order, buffer.size);
                    http_free_buffer(&buffer);
                    scripts[i].url[0] = '\0';
                } else {
                    LOG_INFO("Loaded external script [%d]: %zu bytes URL=%.200s",
                             scripts[i].parse_order, buffer.size, scripts[i].url);

                    scripts[i].content = buffer.data;
                    scripts[i].content_len = buffer.size;

                    patch_loaded_script(&scripts[i]);
                }
            } else {
                LOG_WARN("Failed to fetch script [%d]: %s", scripts[i].parse_order, error);
                if (buffer.data) http_free_buffer(&buffer);
                scripts[i].url[0] = '\0';
            }

            // Pump timers and microtasks after each network response
            pump_timers_and_jobs_after_fetch();
        }
    }

    // Patch inline scripts as well (e.g. the player bootstrap that sets
    // window.ytplayer.config without width/height).
    for (int i = 0; i < script_count; i++) {
        if (scripts[i].type == SCRIPT_TYPE_INLINE && scripts[i].content && scripts[i].content_len > 0) {
            StrBuf patched SB_AUTO = sb_from(scripts[i].content, scripts[i].content_len);
            apply_youtube_player_bootstrap_patch(&patched);
            if (patched.len != scripts[i].content_len ||
                memcmp(patched.data, scripts[i].content, scripts[i].content_len) != 0) {
                char *new_data = (char *)malloc(patched.len + 1);
                if (new_data) {
                    memcpy(new_data, patched.data, patched.len);
                    new_data[patched.len] = '\0';
                    free((void *)scripts[i].content);
                    scripts[i].content = new_data;
                    scripts[i].content_len = patched.len;
                }
            }
        }
    }
    
    // Build execution arrays in parse order
    const char *exec_scripts[MAX_SCRIPTS];
    size_t exec_script_lens[MAX_SCRIPTS];
    int exec_count = 0;
    
    for (int i = 0; i < script_count && exec_count < MAX_SCRIPTS; i++) {
        for (int j = 0; j < script_count; j++) {
            if (scripts[j].parse_order == i) {
                if (scripts[j].type == SCRIPT_TYPE_EXTERNAL && scripts[j].url[0] == '\0') {
                    break;
                }
                if (scripts[j].type == SCRIPT_TYPE_INLINE && 
                    (!scripts[j].content || scripts[j].content_len == 0)) {
                    break;
                }
                if (scripts[j].type == SCRIPT_TYPE_JSON_LD) {
                    break;
                }
                exec_scripts[exec_count] = scripts[j].content;
                exec_script_lens[exec_count] = scripts[j].content_len;
                exec_count++;
                break;
            }
        }
    }
    
    if (exec_count == 0) {
        LOG_ERROR("No valid scripts to execute");
        free_script_infos(scripts, script_count);
        return false;
    }
    
    printf("Executing %d page scripts in document order...\n", exec_count);
    LOG_INFO("Executing %d scripts...", exec_count);
    log_to_file("html_media", "Executing %d scripts...", exec_count);
    for (int i = 0; i < exec_count; i++) {
        fprintf(stderr, "[html_extract] EXEC queue script %d/%d size=%zu\n",
                i, exec_count, exec_script_lens[i]);
    }
    fflush(stderr);

    fprintf(stderr, "[html_extract] CALL js_quickjs_exec_scripts exec_count=%d\n", exec_count);
    fflush(stderr);

    // Pass the original HTML so QuickJS can parse and populate the JS DOM.
    // Without this the page scripts see only the hardcoded skeleton document,
    // which is why the page rendered as a blank white screen.
    bool js_success = js_quickjs_exec_scripts(
        exec_scripts, exec_script_lens, exec_count,
        html, out_result);

    fprintf(stderr, "[html_extract] RETURN js_quickjs_exec_scripts success=%d\n", js_success);
    fflush(stderr);

    log_to_file("html_media", "js_quickjs_exec_scripts returned, success=%d", js_success);
    LOG_INFO("js_quickjs_exec_scripts returned, success=%d", js_success);
    
    free_script_infos(scripts, script_count);
    
    return js_success;
}






/* Domain-specific visitorData extraction removed. */
bool html_extract_visitor_data(const char *html, char *out_vd, size_t out_len) {
    (void)html;
    if (out_vd && out_len > 0) out_vd[0] = '\0';
    return false;
}

/* Domain-specific ytInitialPlayerResponse media extraction removed. */
bool html_extract_yt_player_response_media(const char *html, bool prefer_video,
                                                       char *out_url, size_t out_url_len,
                                                       char *out_mime, size_t out_mime_len,
                                                       char *out_title, size_t out_title_len,
                                                       char *out_thumbnail, size_t out_thumbnail_len) {
    (void)html; (void)prefer_video;
    if (out_url && out_url_len > 0) out_url[0] = '\0';
    if (out_mime && out_mime_len > 0) out_mime[0] = '\0';
    if (out_title && out_title_len > 0) out_title[0] = '\0';
    if (out_thumbnail && out_thumbnail_len > 0) out_thumbnail[0] = '\0';
    return false;
}

/* Domain-specific media URL extraction removed. */
bool html_extract_media_url(const char *html, HtmlMediaCandidate *outCandidate,
                            char *err, size_t errLen) {
    (void)html;
    if (outCandidate) memset(outCandidate, 0, sizeof(HtmlMediaCandidate));
    if (err && errLen > 0) {
        strncpy(err, "Media extraction disabled", errLen - 1);
        err[errLen - 1] = '\0';
    }
    return false;
}
