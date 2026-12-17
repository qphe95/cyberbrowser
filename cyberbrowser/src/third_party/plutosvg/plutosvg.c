#include "plutosvg.h"

#include <stdint.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int plutosvg_version(void)
{
    return PLUTOSVG_VERSION;
}

const char* plutosvg_version_string(void)
{
    return PLUTOSVG_VERSION_STRING;
}

enum {
    TAG_UNKNOWN = 0,
    TAG_CIRCLE,
    TAG_CLIP_PATH, // TODO
    TAG_DEFS,
    TAG_ELLIPSE,
    TAG_G,
    TAG_IMAGE,
    TAG_LINE,
    TAG_LINEAR_GRADIENT,
    TAG_MASK,
    TAG_PATH,
    TAG_PATTERN,
    TAG_POLYGON,
    TAG_POLYLINE,
    TAG_RADIAL_GRADIENT,
    TAG_RECT,
    TAG_STOP,
    TAG_SVG,
    TAG_SYMBOL,
    TAG_USE
};

enum {
    ATTR_UNKNOWN = 0,
    ATTR_CB_MASK,
    ATTR_CB_SLOT,
    ATTR_CLIP_PATH,
    ATTR_FILTER,
    ATTR_CLIP_PATH_UNITS,
    ATTR_CLIP_RULE,
    ATTR_COLOR,
    ATTR_CSS_TRANSFORM,
    ATTR_CX,
    ATTR_CY,
    ATTR_CYBER_MOTION,
    ATTR_D,
    ATTR_DISPLAY,
    ATTR_FILL,
    ATTR_FILL_OPACITY,
    ATTR_FILL_RULE,
    ATTR_FX,
    ATTR_FY,
    ATTR_GRADIENT_TRANSFORM,
    ATTR_GRADIENT_UNITS,
    ATTR_HEIGHT,
    ATTR_HREF,
    ATTR_ID,
    ATTR_MASK,
    ATTR_OFFSET,
    ATTR_OPACITY,
    ATTR_PATTERN_CONTENT_UNITS,
    ATTR_PATTERN_TRANSFORM,
    ATTR_PATTERN_UNITS,
    ATTR_POINTS,
    ATTR_PRESERVE_ASPECT_RATIO,
    ATTR_R,
    ATTR_RX,
    ATTR_RY,
    ATTR_SPREAD_METHOD,
    ATTR_STOP_COLOR,
    ATTR_STOP_OPACITY,
    ATTR_STROKE,
    ATTR_STROKE_DASHARRAY,
    ATTR_STROKE_DASHOFFSET,
    ATTR_STROKE_LINECAP,
    ATTR_STROKE_LINEJOIN,
    ATTR_STROKE_MITERLIMIT,
    ATTR_STROKE_OPACITY,
    ATTR_STROKE_WIDTH,
    ATTR_STYLE,
    ATTR_TRANSFORM,
    ATTR_TRANSFORM_BOX,
    ATTR_TRANSFORM_ORIGIN,
    ATTR_VECTOR_EFFECT,
    ATTR_VIEW_BOX,
    ATTR_VISIBILITY,
    ATTR_WIDTH,
    ATTR_X,
    ATTR_X1,
    ATTR_X2,
    ATTR_Y,
    ATTR_Y1,
    ATTR_Y2
};

#define MAX_NAME 19

typedef struct {
    const char* name;
    int id;
} name_entry_t;

static int name_entry_compare(const void* a, const void* b)
{
    const char* name = a;
    const name_entry_t* entry = b;
    return strcmp(name, entry->name);
}

static int lookupid(const char* data, size_t length, const name_entry_t* table, size_t count)
{
    if(length > MAX_NAME)
        return 0;
    char name[MAX_NAME + 1];
    for(int i = 0; i < length; i++)
        name[i] = data[i];
    name[length] = '\0';

    name_entry_t* entry = bsearch(name, table, count / sizeof(name_entry_t), sizeof(name_entry_t), name_entry_compare);
    if(entry == NULL)
        return 0;
    return entry->id;
}

static int elementid(const char* data, size_t length)
{
    static const name_entry_t table[] = {
        {"circle", TAG_CIRCLE},
        {"clipPath", TAG_CLIP_PATH},
        {"defs", TAG_DEFS},
        {"ellipse", TAG_ELLIPSE},
        {"g", TAG_G},
        {"image", TAG_IMAGE},
        {"line", TAG_LINE},
        {"linearGradient", TAG_LINEAR_GRADIENT},
        {"mask", TAG_MASK},
        {"path", TAG_PATH},
        {"pattern", TAG_PATTERN},
        {"polygon", TAG_POLYGON},
        {"polyline", TAG_POLYLINE},
        {"radialGradient", TAG_RADIAL_GRADIENT},
        {"rect", TAG_RECT},
        {"stop", TAG_STOP},
        {"svg", TAG_SVG},
        {"symbol", TAG_SYMBOL},
        {"use", TAG_USE}
    };

    return lookupid(data, length, table, sizeof(table));
}

static int attributeid(const char* data, size_t length)
{
    static const name_entry_t table[] = {
        {"cb-mask", ATTR_CB_MASK},
        {"cb-slot", ATTR_CB_SLOT},
        {"clip-path", ATTR_CLIP_PATH},
        {"clip-rule", ATTR_CLIP_RULE},
        {"clipPathUnits", ATTR_CLIP_PATH_UNITS},
        {"color", ATTR_COLOR},
        {"css-transform", ATTR_CSS_TRANSFORM},
        {"cx", ATTR_CX},
        {"cy", ATTR_CY},
        {"cyber-motion", ATTR_CYBER_MOTION},
        {"d", ATTR_D},
        {"display", ATTR_DISPLAY},
        {"fill", ATTR_FILL},
        {"fill-opacity", ATTR_FILL_OPACITY},
        {"fill-rule", ATTR_FILL_RULE},
        {"filter", ATTR_FILTER},
        {"fx", ATTR_FX},
        {"fy", ATTR_FY},
        {"gradientTransform", ATTR_GRADIENT_TRANSFORM},
        {"gradientUnits", ATTR_GRADIENT_UNITS},
        {"height", ATTR_HEIGHT},
        {"href", ATTR_HREF},
        {"id", ATTR_ID},
        {"mask", ATTR_MASK},
        {"offset", ATTR_OFFSET},
        {"opacity", ATTR_OPACITY},
        {"patternContentUnits", ATTR_PATTERN_CONTENT_UNITS},
        {"patternTransform", ATTR_PATTERN_TRANSFORM},
        {"patternUnits", ATTR_PATTERN_UNITS},
        {"points", ATTR_POINTS},
        {"preserveAspectRatio", ATTR_PRESERVE_ASPECT_RATIO},
        {"r", ATTR_R},
        {"rx", ATTR_RX},
        {"ry", ATTR_RY},
        {"spreadMethod", ATTR_SPREAD_METHOD},
        {"stop-color", ATTR_STOP_COLOR},
        {"stop-opacity", ATTR_STOP_OPACITY},
        {"stroke", ATTR_STROKE},
        {"stroke-dasharray", ATTR_STROKE_DASHARRAY},
        {"stroke-dashoffset", ATTR_STROKE_DASHOFFSET},
        {"stroke-linecap", ATTR_STROKE_LINECAP},
        {"stroke-linejoin", ATTR_STROKE_LINEJOIN},
        {"stroke-miterlimit", ATTR_STROKE_MITERLIMIT},
        {"stroke-opacity", ATTR_STROKE_OPACITY},
        {"stroke-width", ATTR_STROKE_WIDTH},
        {"style", ATTR_STYLE},
        {"transform", ATTR_TRANSFORM},
        {"transform-box", ATTR_TRANSFORM_BOX},
        {"transform-origin", ATTR_TRANSFORM_ORIGIN},
        {"vector-effect", ATTR_VECTOR_EFFECT},
        {"viewBox", ATTR_VIEW_BOX},
        {"visibility", ATTR_VISIBILITY},
        {"width", ATTR_WIDTH},
        {"x", ATTR_X},
        {"x1", ATTR_X1},
        {"x2", ATTR_X2},
        {"xlink:href", ATTR_HREF},
        {"y", ATTR_Y},
        {"y1", ATTR_Y1},
        {"y2", ATTR_Y2}
    };

    return lookupid(data, length, table, sizeof(table));
}

static int cssattributeid(const char* data, size_t length)
{
    static const name_entry_t table[] = {
        {"clip-path", ATTR_CLIP_PATH},
        {"clip-rule", ATTR_CLIP_RULE},
        {"color", ATTR_COLOR},
        {"display", ATTR_DISPLAY},
        {"fill", ATTR_FILL},
        {"fill-opacity", ATTR_FILL_OPACITY},
        {"fill-rule", ATTR_FILL_RULE},
        {"filter", ATTR_FILTER},
        {"mask", ATTR_MASK},
        {"opacity", ATTR_OPACITY},
        {"stop-color", ATTR_STOP_COLOR},
        {"stop-opacity", ATTR_STOP_OPACITY},
        {"stroke", ATTR_STROKE},
        {"stroke-dasharray", ATTR_STROKE_DASHARRAY},
        {"stroke-dashoffset", ATTR_STROKE_DASHOFFSET},
        {"stroke-linecap", ATTR_STROKE_LINECAP},
        {"stroke-linejoin", ATTR_STROKE_LINEJOIN},
        {"stroke-miterlimit", ATTR_STROKE_MITERLIMIT},
        {"stroke-opacity", ATTR_STROKE_OPACITY},
        {"stroke-width", ATTR_STROKE_WIDTH},
        {"transform-box", ATTR_TRANSFORM_BOX},
        {"transform-origin", ATTR_TRANSFORM_ORIGIN},
        {"vector-effect", ATTR_VECTOR_EFFECT},
        {"visibility", ATTR_VISIBILITY}
    };

    return lookupid(data, length, table, sizeof(table));
}

typedef struct {
    const char* data;
    size_t length;
} string_t;

typedef struct attribute {
    int id;
    string_t value;
    struct attribute* next;
} attribute_t;

typedef struct element {
    int id;
    struct element* parent;
    struct element* last_child;
    struct element* first_child;
    struct element* next_sibling;
    struct attribute* attributes;
} element_t;

typedef struct heap_chunk {
    struct heap_chunk* next;
} heap_chunk_t;

typedef struct {
    heap_chunk_t* chunk;
    size_t size;
} heap_t;

static heap_t* heap_create(void)
{
    heap_t* heap = malloc(sizeof(heap_t));
    heap->chunk = NULL;
    heap->size = 0;
    return heap;
}

#define CHUNK_SIZE 4096
#define ALIGN_SIZE(size) (((size) + 7ul) & ~7ul)

static void* heap_alloc(heap_t* heap, size_t size)
{
    size = ALIGN_SIZE(size);
    if(heap->chunk == NULL || heap->size + size > CHUNK_SIZE) {
        heap_chunk_t* chunk = malloc(CHUNK_SIZE + sizeof(heap_chunk_t));
        chunk->next = heap->chunk;
        heap->chunk = chunk;
        heap->size = 0;
    }

    void* data = (char*)(heap->chunk) + sizeof(heap_chunk_t) + heap->size;
    heap->size += size;
    return data;
}

static void heap_destroy(heap_t* heap)
{
    while(heap->chunk) {
        heap_chunk_t* chunk = heap->chunk;
        heap->chunk = chunk->next;
        free(chunk);
    }

    free(heap);
}

typedef struct hashmap_entry {
    size_t hash;
    string_t name;
    void* value;
    struct hashmap_entry* next;
} hashmap_entry_t;

typedef struct {
    hashmap_entry_t** buckets;
    size_t size;
    size_t capacity;
} hashmap_t;

static hashmap_t* hashmap_create(void)
{
    hashmap_t* map = malloc(sizeof(hashmap_t));
    map->buckets = calloc(16, sizeof(hashmap_entry_t*));
    map->size = 0;
    map->capacity = 16;
    return map;
}

static size_t hashmap_hash(const char* data, size_t length)
{
    size_t h = length;
    for(size_t i = 0; i < length; i++) {
        h = h * 31 + *data;
        ++data;
    }

    return h;
}

static bool hashmap_eq(const hashmap_entry_t* entry, const char* data, size_t length)
{
    const string_t* name = &entry->name;
    if(name->length != length)
        return false;
    for(size_t i = 0; i < length; i++) {
        if(data[i] != name->data[i]) {
            return false;
        }
    }

    return true;
}

static void hashmap_expand(hashmap_t* map)
{
    if(map->size > (map->capacity * 3 / 4)) {
        size_t newcapacity = map->capacity << 1;
        hashmap_entry_t** newbuckets = calloc(newcapacity, sizeof(hashmap_entry_t*));
        for(size_t i = 0; i < map->capacity; i++) {
            hashmap_entry_t* entry = map->buckets[i];
            while(entry) {
                hashmap_entry_t* next = entry->next;
                size_t index = entry->hash & (newcapacity - 1);
                entry->next = newbuckets[index];
                newbuckets[index] = entry;
                entry = next;
            }
        }

        free(map->buckets);
        map->buckets = newbuckets;
        map->capacity = newcapacity;
    }
}

static void hashmap_put(hashmap_t* map, heap_t* heap, const char* data, size_t length, void* value)
{
    size_t hash = hashmap_hash(data, length);
    size_t index = hash & (map->capacity - 1);

    hashmap_entry_t** p = &map->buckets[index];
    while(true) {
        hashmap_entry_t* current = *p;
        if(current == NULL) {
            hashmap_entry_t* entry = heap_alloc(heap, sizeof(hashmap_entry_t));
            entry->name.data = data;
            entry->name.length = length;
            entry->hash = hash;
            entry->value = value;
            entry->next = NULL;
            *p = entry;
            map->size += 1;
            hashmap_expand(map);
            break;
        }

        if(current->hash == hash && hashmap_eq(current, data, length)) {
            current->value = value;
            break;
        }

        p = &current->next;
    }
}

static void* hashmap_get(const hashmap_t* map, const char* data, size_t length)
{
    size_t hash = hashmap_hash(data, length);
    size_t index = hash & (map->capacity - 1);

    hashmap_entry_t* entry = map->buckets[index];
    while(entry) {
        if(entry->hash == hash && hashmap_eq(entry, data, length))
            return entry->value;
        entry = entry->next;
    }

    return NULL;
}

static void hashmap_destroy(hashmap_t* map)
{
    if(map == NULL)
        return;
    free(map->buckets);
    free(map);
}

static inline const string_t* find_attribute(const element_t* element, int id, bool inherit)
{
    do {
        const attribute_t* attribute = element->attributes;
        while(attribute != NULL) {
            if(attribute->id == id) {
                const string_t* value = &attribute->value;
                if(inherit && value->length == 7 && strncmp(value->data, "inherit", 7) == 0)
                    break;
                /* (an empty one, fill="": no value, as browsers have it -- the parent's; The Verge's sign-in icon went black) */
                if(inherit) {
                    size_t k = 0;
                    while(k < value->length && (value->data[k] == ' ' || value->data[k] == '\t' || value->data[k] == '\n' || value->data[k] == '\r'))
                        ++k;
                    if(k == value->length)
                        break;
                }
                return value;
            }

            attribute = attribute->next;
        }

        element = element->parent;
    } while(inherit && element);
    return NULL;
}

static inline bool has_attribute(const element_t* element, int id)
{
    const attribute_t* attribute = element->attributes;
    while(attribute != NULL) {
        if(attribute->id == id)
            return true;
        attribute = attribute->next;
    }

    return false;
}

#define IS_NUM(c) ((c) >= '0' && (c) <= '9')
#define IS_ALPHA(c) (((c) >= 'a' && (c) <= 'z') || ((c) >= 'A' && (c) <= 'Z'))
#define IS_WS(c) ((c) == ' ' || (c) == '\t' || (c) == '\n' || (c) == '\r')

static inline bool parse_float(const char** begin, const char* end, float* number)
{
    const char* it = *begin;
    float integer = 0;
    float fraction = 0;
    float exponent = 0;
    int sign = 1;
    int expsign = 1;

    if(it < end && *it == '+')
        ++it;
    else if(it < end && *it == '-') {
        ++it;
        sign = -1;
    }

    if(it >= end || (*it != '.' && !IS_NUM(*it)))
        return false;
    if(IS_NUM(*it)) {
        do {
            integer = 10.f * integer + (*it++ - '0');
        } while(it < end && IS_NUM(*it));
    }

    if(it < end && *it == '.') {
        ++it;
        if(it >= end || !IS_NUM(*it))
            return false;
        float divisor = 1.f;
        do {
            fraction = 10.f * fraction + (*it++ - '0');
            divisor *= 10.f;
        } while(it < end && IS_NUM(*it));
        fraction /= divisor;
    }

    if(it + 1 < end && (it[0] == 'e' || it[0] == 'E') && (it[1] != 'x' && it[1] != 'm')) {
        ++it;
        if(it < end && *it == '+')
            ++it;
        else if(it < end && *it == '-') {
            ++it;
            expsign = -1;
        }

        if(it >= end || !IS_NUM(*it))
            return false;
        do {
            exponent = 10 * exponent + (*it++ - '0');
        } while(it < end && IS_NUM(*it));
    }

    *begin = it;
    *number = sign * (integer + fraction);
    if(exponent)
        *number *= powf(10.f, expsign * exponent);
    return *number >= -FLT_MAX && *number <= FLT_MAX;
}

static inline bool skip_string(const char** begin, const char* end, const char* data)
{
    const char* it = *begin;
    while(it < end && *data && *it == *data) {
        ++data;
        ++it;
    }

    if(*data == '\0') {
        *begin = it;
        return true;
    }

    return false;
}

static inline const char* string_find(const char* it, const char* end, const char* data)
{
    while(it < end) {
        const char* begin = it;
        if(skip_string(&it, end, data))
            return begin;
        ++it;
    }

    return NULL;
}

static inline bool skip_delim(const char** begin, const char* end, const char delim)
{
    const char* it = *begin;
    if(it < end && *it == delim) {
        *begin = it + 1;
        return true;
    }

    return false;
}

static inline bool skip_ws(const char** begin, const char* end)
{
    const char* it = *begin;
    while(it < end && IS_WS(*it))
        ++it;
    *begin = it;
    return it < end;
}

static inline bool skip_ws_delim(const char** begin, const char* end, char delim)
{
    const char* it = *begin;
    if(it < end && !IS_WS(*it) && *it != delim)
        return false;
    if(skip_ws(&it, end)) {
        if(skip_delim(&it, end, delim)) {
            skip_ws(&it, end);
        }
    }

    *begin = it;
    return it < end;
}

static inline bool skip_ws_comma(const char** begin, const char* end)
{
    return skip_ws_delim(begin, end, ',');
}

static inline const char* rtrim(const char* begin, const char* end)
{
    while(end > begin && IS_WS(end[-1]))
        --end;
    return end;
}

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (hi) < (v) ? (hi) : (v))

static bool parse_number(const element_t* element, int id, float* number, bool percent, bool inherit)
{
    const string_t* value = find_attribute(element, id, inherit);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(!parse_float(&it, end, number))
        return false;
    if(percent) {
        if(skip_delim(&it, end, '%'))
            *number /= 100.f;
        *number = CLAMP(*number, 0.f, 1.f);
    }

    return true;
}

typedef enum {
    length_type_unknown,
    length_type_fixed,
    length_type_percent
} length_type_t;

typedef struct {
    float value;
    length_type_t type;
} length_t;

#define is_length_zero(length) ((length).value == 0)
#define is_length_valid(length) ((length).type != length_type_unknown)

static bool parse_length_value(const char** begin, const char* end, length_t* length, bool negative)
{
    float value = 0;
    const char* it = *begin;
    if(!parse_float(&it, end, &value))
        return false;
    if(!negative && value < 0.f) {
        return false;
    }

    char units[2] = {0, 0};
    if(it + 0 < end)
        units[0] = it[0];
    if(it + 1 < end) {
        units[1] = it[1];
    }

    static const float dpi = 96.f;
    switch(units[0]) {
    case '%':
        length->value = value;
        length->type = length_type_percent;
        it += 1;
        break;
    case 'p':
        if(units[1] == 'x')
            length->value = value;
        else if(units[1] == 'c')
            length->value = value * dpi / 6.f;
        else if(units[1] == 't')
            length->value = value * dpi / 72.f;
        else
            return false;
        length->type = length_type_fixed;
        it += 2;
        break;
    case 'i':
        if(units[1] == 'n')
            length->value = value * dpi;
        else
            return false;
        length->type = length_type_fixed;
        it += 2;
        break;
    case 'c':
        if(units[1] == 'm')
            length->value = value * dpi / 2.54f;
        else
            return false;
        length->type = length_type_fixed;
        it += 2;
        break;
    case 'm':
        if(units[1] == 'm')
            length->value = value * dpi / 25.4f;
        else
            return false;
        length->type = length_type_fixed;
        it += 2;
        break;
    default:
        length->value = value;
        length->type = length_type_fixed;
        break;
    }

    *begin = it;
    return true;
}

static bool parse_length(const element_t* element, int id, length_t* length, bool negative, bool inherit)
{
    const string_t* value = find_attribute(element, id, inherit);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(parse_length_value(&it, end, length, negative))
        return it == end;
    return false;
}

static inline float convert_length(const length_t* length, float maximum)
{
    if(length->type == length_type_percent)
        return length->value * maximum / 100.f;
    return length->value;
}

typedef enum {
    color_type_fixed,
    color_type_current
} color_type_t;

typedef struct {
    color_type_t type;
    uint32_t value;
} color_t;

typedef enum {
    paint_type_none,
    paint_type_color,
    paint_type_url,
    paint_type_var
} paint_type_t;

typedef struct {
    paint_type_t type;
    color_t color;
    string_t id;
} paint_t;

static bool parse_color_value(const char** begin, const char* end, color_t* color)
{
    const char* it = *begin;
    if(skip_string(&it, end, "currentColor")) {
        color->type = color_type_current;
        color->value = 0xFF000000;
    } else {
        plutovg_color_t value;
        int length = plutovg_color_parse(&value, it, end - it);
        if(length == 0)
            return false;
        color->type = color_type_fixed;
        color->value = plutovg_color_to_argb32(&value);
        it += length;
    }

    *begin = it;
    skip_ws(begin, end);
    return true;
}

static bool parse_color(const element_t* element, int id, color_t* color, bool inherit)
{
    const string_t* value = find_attribute(element, id, inherit);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(parse_color_value(&it, end, color))
        return it == end;
    return false;
}

static bool parse_url_value(const char** begin, const char* end, string_t* id)
{
    const char* it = *begin;
    if(!skip_string(&it, end, "url")
        || !skip_ws(&it, end)
        || !skip_delim(&it, end, '(')
        || !skip_ws(&it, end)) {
        return false;
    }

    if(!skip_delim(&it, end, '#'))
        return false;
    id->data = it;
    id->length = 0;
    while(it < end && *it != ')') {
        ++id->length;
        ++it;
    }

    if(!skip_delim(&it, end, ')'))
        return false;
    *begin = it;
    skip_ws(begin, end);
    return true;
}

#define IS_STARTNAMECHAR(c) (IS_ALPHA(c) ||  (c) == '_' || (c) == ':')
#define IS_NAMECHAR(c) (IS_STARTNAMECHAR(c) || IS_NUM(c) || (c) == '-' || (c) == '.')

static bool parse_paint(const element_t* element, int id, paint_t* paint)
{
    const string_t* value = find_attribute(element, id, true);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(skip_string(&it, end, "none")) {
        paint->type = paint_type_none;
        return !skip_ws(&it, end);
    }

    if(parse_url_value(&it, end, &paint->id)) {
        paint->type = paint_type_url;
        paint->color.value = 0x00000000;
        if(skip_ws(&it, end)) {
            if(!parse_color_value(&it, end, &paint->color)) {
                return false;
            }
        }

        return it == end;
    }

    if(skip_string(&it, end, "var")) {
        if(!skip_ws(&it, end)
            || !skip_delim(&it, end, '(')
            || !skip_ws(&it, end)) {
            return false;
        }

        if(!skip_string(&it, end, "--"))
            return false;
        const char* begin = it;
        while(it < end && IS_NAMECHAR(*it))
            ++it;
        paint->type = paint_type_var;
        paint->id.data = begin;
        paint->id.length = it - begin;
        paint->color.value = 0x00000000;
        skip_ws(&it, end);
        if(skip_delim(&it, end, ',')) {
            skip_ws(&it, end);
            if(!parse_color_value(&it, end, &paint->color)) {
                return false;
            }
        }

        return skip_delim(&it, end, ')') && !skip_ws(&it, end);
    }

    if(parse_color_value(&it, end, &paint->color)) {
        paint->type = paint_type_color;
        return it == end;
    }

    return false;
}

static bool parse_view_box(const element_t* element, int id, plutovg_rect_t* view_box)
{
    const string_t* value = find_attribute(element, id, false);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;

    float x, y, w, h;
    if(!parse_float(&it, end, &x)
        || !skip_ws_comma(&it, end)
        || !parse_float(&it, end, &y)
        || !skip_ws_comma(&it, end)
        || !parse_float(&it, end, &w)
        || !skip_ws_comma(&it, end)
        || !parse_float(&it, end, &h)
        || skip_ws(&it, end)) {
        return false;
    }

    if(w <= 0.f || h <= 0.f)
        return false;
    view_box->x = x;
    view_box->y = y;
    view_box->w = w;
    view_box->h = h;
    return true;
}

typedef enum {
    view_align_none,
    view_align_x_min_y_min,
    view_align_x_mid_y_min,
    view_align_x_max_y_min,
    view_align_x_min_y_mid,
    view_align_x_mid_y_mid,
    view_align_x_max_y_mid,
    view_align_x_min_y_max,
    view_align_x_mid_y_max,
    view_align_x_max_y_max
} view_align_t;

typedef enum {
    view_scale_meet,
    view_scale_slice
} view_scale_t;

typedef struct {
    view_align_t align;
    view_scale_t scale;
} view_position_t;

static bool parse_view_position(const element_t* element, int id, view_position_t* position)
{
    const string_t* value = find_attribute(element, id, false);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(skip_string(&it, end, "none"))
        position->align = view_align_none;
    else if(skip_string(&it, end, "xMinYMin"))
        position->align = view_align_x_min_y_min;
    else if(skip_string(&it, end, "xMidYMin"))
        position->align = view_align_x_mid_y_min;
    else if(skip_string(&it, end, "xMaxYMin"))
        position->align = view_align_x_max_y_min;
    else if(skip_string(&it, end, "xMinYMid"))
        position->align = view_align_x_min_y_mid;
    else if(skip_string(&it, end, "xMidYMid"))
        position->align = view_align_x_mid_y_mid;
    else if(skip_string(&it, end, "xMaxYMid"))
        position->align = view_align_x_max_y_mid;
    else if(skip_string(&it, end, "xMinYMax"))
        position->align = view_align_x_min_y_max;
    else if(skip_string(&it, end, "xMidYMax"))
        position->align = view_align_x_mid_y_max;
    else if(skip_string(&it, end, "xMaxYMax"))
        position->align = view_align_x_max_y_max;
    else
        return false;
    position->scale = view_scale_meet;
    if(position->align != view_align_none) {
        skip_ws(&it, end);
        if(skip_string(&it, end, "meet"))
            position->scale = view_scale_meet;
        else if(skip_string(&it, end, "slice")) {
            position->scale = view_scale_slice;
        }
    }

    return !skip_ws(&it, end);
}

static bool parse_transform(const element_t* element, int id, plutovg_matrix_t* matrix)
{
    const string_t* value = find_attribute(element, id, false);
    if(value == NULL)
        return false;
    /* (cyberbrowser: an invalid list leaves the matrix as it was) */
    plutovg_matrix_t m;
    if(!plutovg_matrix_parse(&m, value->data, value->length))
        return false;
    *matrix = m;
    return true;
}

static bool parse_points(const element_t* element, int id, plutovg_path_t* path)
{
    const string_t* value = find_attribute(element, id, false);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;

    bool requires_move = true;
    while(it < end) {
        float x, y;
        if(!parse_float(&it, end, &x)
            || !skip_ws_comma(&it, end)
            || !parse_float(&it, end, &y)) {
            return false;
        }

        skip_ws_comma(&it, end);
        if(requires_move)
            plutovg_path_move_to(path, x, y);
        else
            plutovg_path_line_to(path, x, y);
        requires_move = false;
    }

    if(element->id == TAG_POLYGON)
        plutovg_path_close(path);
    return true;
}

static bool parse_path(const element_t* element, int id, plutovg_path_t* path)
{
    const string_t* value = find_attribute(element, id, false);
    if(value == NULL)
        return false;
    return plutovg_path_parse(path, value->data, value->length);
}

#define MAX_DASHES 128

typedef struct {
    length_t data[MAX_DASHES];
    size_t size;
} stroke_dash_array_t;

static bool parse_dash_array(const element_t* element, int id, stroke_dash_array_t* dash_array)
{
    const string_t* value = find_attribute(element, id, true);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    while(it < end && dash_array->size < MAX_DASHES) {
        if(!parse_length_value(&it, end, dash_array->data + dash_array->size, false))
            return false;
        skip_ws_comma(&it, end);
        dash_array->size += 1;
    }

    return true;
}

static bool parse_line_cap(const element_t* element, int id, plutovg_line_cap_t* line_cap)
{
    const string_t* value = find_attribute(element, id, true);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(skip_string(&it, end, "butt"))
        *line_cap = PLUTOVG_LINE_CAP_BUTT;
    else if(skip_string(&it, end, "round"))
        *line_cap = PLUTOVG_LINE_CAP_ROUND;
    else if(skip_string(&it, end, "square"))
        *line_cap = PLUTOVG_LINE_CAP_SQUARE;
    return !skip_ws(&it, end);
}

static bool parse_line_join(const element_t* element, int id, plutovg_line_join_t* line_join)
{
    const string_t* value = find_attribute(element, id, true);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(skip_string(&it, end, "miter"))
        *line_join = PLUTOVG_LINE_JOIN_MITER;
    else if(skip_string(&it, end, "round"))
        *line_join = PLUTOVG_LINE_JOIN_ROUND;
    else if(skip_string(&it, end, "bevel"))
        *line_join = PLUTOVG_LINE_JOIN_BEVEL;
    return !skip_ws(&it, end);
}

static bool parse_fill_rule(const element_t* element, int id, plutovg_fill_rule_t* fill_rule)
{
    const string_t* value = find_attribute(element, id, true);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(skip_string(&it, end, "nonzero"))
        *fill_rule = PLUTOVG_FILL_RULE_NON_ZERO;
    else if(skip_string(&it, end, "evenodd"))
        *fill_rule = PLUTOVG_FILL_RULE_EVEN_ODD;
    return !skip_ws(&it, end);
}

static bool parse_spread_method(const element_t* element, int id, plutovg_spread_method_t* spread_method)
{
    const string_t* value = find_attribute(element, id, false);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(skip_string(&it, end, "pad"))
        *spread_method = PLUTOVG_SPREAD_METHOD_PAD;
    else if(skip_string(&it, end, "reflect"))
        *spread_method = PLUTOVG_SPREAD_METHOD_REFLECT;
    else if(skip_string(&it, end, "repeat"))
        *spread_method = PLUTOVG_SPREAD_METHOD_REPEAT;
    return !skip_ws(&it, end);
}

typedef enum {
    display_inline,
    display_none
} display_t;

static bool parse_display(const element_t* element, int id, display_t* display)
{
    const string_t* value = find_attribute(element, id, false);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(skip_string(&it, end, "inline"))
        *display = display_inline;
    else if(skip_string(&it, end, "none"))
        *display = display_none;
    return !skip_ws(&it, end);
}

typedef enum {
    visibility_visible,
    visibility_hidden,
    visibility_collapse
} visibility_t;

static bool parse_visibility(const element_t* element, int id, visibility_t* visibility)
{
    const string_t* value = find_attribute(element, id, true);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(skip_string(&it, end, "visible"))
        *visibility = visibility_visible;
    else if(skip_string(&it, end, "hidden"))
        *visibility = visibility_hidden;
    else if(skip_string(&it, end, "collapse"))
        *visibility = visibility_collapse;
    return !skip_ws(&it, end);
}

typedef enum {
    units_type_object_bounding_box,
    units_type_user_space_on_use
} units_type_t;

static bool parse_units_type(const element_t* element, int id, units_type_t* units_type)
{
    const string_t* value = find_attribute(element, id, false);
    if(value == NULL)
        return false;
    const char* it = value->data;
    const char* end = it + value->length;
    if(skip_string(&it, end, "objectBoundingBox"))
        *units_type = units_type_object_bounding_box;
    else if(skip_string(&it, end, "userSpaceOnUse"))
        *units_type = units_type_user_space_on_use;
    return !skip_ws(&it, end);
}

struct plutosvg_document {
    heap_t* heap;
    plutovg_path_t* path;
    hashmap_t* id_cache;
    element_t* root_element;
    plutovg_destroy_func_t destroy_func;
    void* closure;
    float width;
    float height;
};

static plutosvg_document_t* plutosvg_document_create(float width, float height, plutovg_destroy_func_t destroy_func, void* closure)
{
    plutosvg_document_t* document = malloc(sizeof(plutosvg_document_t));
    document->heap = heap_create();
    document->path = plutovg_path_create();
    document->id_cache = NULL;
    document->root_element = NULL;
    document->destroy_func = destroy_func;
    document->closure = closure;
    document->width = width;
    document->height = height;
    return document;
}

void plutosvg_document_destroy(plutosvg_document_t* document)
{
    if(document == NULL)
        return;
    plutovg_path_destroy(document->path);
    hashmap_destroy(document->id_cache);
    heap_destroy(document->heap);
    if(document->destroy_func)
        document->destroy_func(document->closure);
    free(document);
}

static void add_attribute(element_t* element, plutosvg_document_t* document, int id, const char* data, size_t length)
{
    attribute_t* attribute = heap_alloc(document->heap, sizeof(attribute_t));
    attribute->id = id;
    attribute->value.data = data;
    attribute->value.length = length;
    attribute->next = element->attributes;
    element->attributes = attribute;
}

#define IS_CSS_STARTNAMECHAR(c) (IS_ALPHA(c) || c == '_')
#define IS_CSS_NAMECHAR(c) (IS_CSS_STARTNAMECHAR(c) || IS_NUM(c) || c == '-')

static void parse_style(const char* data, int length, element_t* element, plutosvg_document_t* document)
{
    const char* it = data;
    const char* end = it + length;
    /* (a declaration it can't read (a custom property's "--x: 0", an empty one ";;") skipped to the next ';', as
     * CSS does: stopping there lost every declaration after it) */
    while(it < end) {
        while(it < end && (*it == ';' || *it == ' ' || *it == '\t' || *it == '\n' || *it == '\r'))
            ++it;
        if(it >= end)
            break;
        if(!IS_CSS_STARTNAMECHAR(*it)) {
            while(it < end && *it != ';')
                ++it;
            continue;
        }
        data = it++;
        while(it < end && IS_CSS_NAMECHAR(*it))
            ++it;
        int id = cssattributeid(data, it - data);
        skip_ws(&it, end);
        if(it >= end || *it != ':') {
            while(it < end && *it != ';')
                ++it;
            continue;
        }
        ++it;
        skip_ws(&it, end);
        data = it;
        while(it < end && *it != ';')
            ++it;
        length = rtrim(data, it) - data;
        if(id && element)
            add_attribute(element, document, id, data, length);
    }
}

static bool parse_attributes(const char** begin, const char* end, element_t* element, plutosvg_document_t* document)
{
    const char* it = *begin;
    while(it < end && IS_STARTNAMECHAR(*it)) {
        const char* data = it++;
        while(it < end && IS_NAMECHAR(*it))
            ++it;
        int id = attributeid(data, it - data);
        skip_ws(&it, end);
        if(it >= end || *it != '=')
            return false;
        ++it;
        skip_ws(&it, end);
        if(it >= end || (*it != '"' && *it != '\''))
            return false;
        const char quote = *it++;
        skip_ws(&it, end);
        data = it;
        while(it < end && *it != quote)
            ++it;
        if(it >= end || *it != quote)
            return false;
        int length = rtrim(data, it) - data;
        if(id && element) {
            if(id == ATTR_ID) {
                if(document->id_cache == NULL)
                    document->id_cache = hashmap_create();
                hashmap_put(document->id_cache, document->heap, data, length, element);
            } else if(id == ATTR_STYLE) {
                parse_style(data, length, element, document);
            } else {
                add_attribute(element, document, id, data, length);
            }
        }

        ++it;
        skip_ws(&it, end);
    }

    *begin = it;
    return true;
}

plutosvg_document_t* plutosvg_document_load_from_data(const char* data, int length, float width, float height, plutovg_destroy_func_t destroy_func, void* closure)
{
    if(length == -1)
        length = strlen(data);
    if(length >= 3) {
        const uint8_t* buffer = (const uint8_t*)(data);

        const uint8_t c1 = buffer[0];
        const uint8_t c2 = buffer[1];
        const uint8_t c3 = buffer[2];
        if(c1 == 0xEF && c2 == 0xBB && c3 == 0xBF) {
            data += 3;
            length -= 3;
        }
    }

    const char* it = data;
    const char* end = it + length;

    plutosvg_document_t* document = plutosvg_document_create(width, height, destroy_func, closure);
    element_t* current = NULL;
    int ignoring = 0;
    while(it < end) {
        if(current == NULL) {
            while(it < end && IS_WS(*it))
                ++it;
            if(it >= end) {
                break;
            }
        } else {
            while(it < end && *it != '<') {
                ++it;
            }
        }

        if(it >= end || *it != '<')
            goto error;
        ++it;
        if(it < end && *it == '?') {
            ++it;
            if(!skip_string(&it, end, "xml"))
                goto error;
            skip_ws(&it, end);
            if(!parse_attributes(&it, end, NULL, NULL))
                goto error;
            if(!skip_string(&it, end, "?>"))
                goto error;
            skip_ws(&it, end);
            continue;
        }

        if(it < end && *it == '!') {
            ++it;
            if(skip_string(&it, end, "--")) {
                const char* begin = string_find(it, end, "-->");
                if(begin == NULL)
                    goto error;
                it = begin + 3;
                skip_ws(&it, end);
                continue;
            }

            if(skip_string(&it, end, "[CDATA[")) {
                const char* begin = string_find(it, end, "]]>");
                if(begin == NULL)
                    goto error;
                it = begin + 3;
                skip_ws(&it, end);
                continue;
            }

            if(skip_string(&it, end, "DOCTYPE")) {
                while(it < end && *it != '>') {
                    if(*it == '[') {
                        ++it;
                        int depth = 1;
                        while(it < end && depth > 0) {
                            if(*it == '[') ++depth;
                            else if(*it == ']') --depth;
                            ++it;
                        }
                    } else {
                        ++it;
                    }
                }

                if(!skip_delim(&it, end, '>'))
                    goto error;
                skip_ws(&it, end);
                continue;
            }

            goto error;
        }

        if(it < end && *it == '/') {
            if(current == NULL && ignoring == 0)
                goto error;
            ++it;
            if(it >= end || !IS_STARTNAMECHAR(*it))
                goto error;
            const char* begin = it++;
            while(it < end && IS_NAMECHAR(*it))
                ++it;
            if(ignoring == 0) {
                int id = elementid(begin, it - begin);
                if(id != current->id)
                    goto error;
                current = current->parent;
            } else {
                --ignoring;
            }

            skip_ws(&it, end);
            if(it >= end || *it != '>')
                goto error;
            ++it;
            continue;
        }

        if(it >= end || !IS_STARTNAMECHAR(*it))
            goto error;
        const char* begin = it++;
        while(it < end && IS_NAMECHAR(*it))
            ++it;
        element_t* element = NULL;
        if(ignoring > 0) {
            ++ignoring;
        } else {
            int id = elementid(begin, it - begin);
            if(id == TAG_UNKNOWN) {
                ignoring = 1;
            } else {
                if(document->root_element && current == NULL)
                    goto error;
                element = heap_alloc(document->heap, sizeof(element_t));
                element->id = id;
                element->parent = NULL;
                element->next_sibling = NULL;
                element->first_child = NULL;
                element->last_child = NULL;
                element->attributes = NULL;
                if(document->root_element == NULL) {
                    if(element->id != TAG_SVG)
                        goto error;
                    document->root_element = element;
                } else {
                    element->parent = current;
                    if(current->last_child) {
                        current->last_child->next_sibling = element;
                        current->last_child = element;
                    } else {
                        current->last_child = element;
                        current->first_child = element;
                    }
                }
            }
        }

        skip_ws(&it, end);
        if(!parse_attributes(&it, end, element, document))
            goto error;
        if(it < end && *it == '>') {
            if(element)
                current = element;
            ++it;
            continue;
        }

        if(it < end && *it == '/') {
            ++it;
            if(it >= end || *it != '>')
                goto error;
            if(ignoring > 0)
                --ignoring;
            ++it;
            continue;
        }

        goto error;
    }

    if(it == end && ignoring == 0 && current == NULL && document->root_element) {
        length_t w = {100, length_type_percent};
        length_t h = {100, length_type_percent};

        parse_length(document->root_element, ATTR_WIDTH, &w, false, false);
        parse_length(document->root_element, ATTR_HEIGHT, &h, false, false);

        float intrinsic_width = convert_length(&w, width);
        float intrinsic_height = convert_length(&h, height);
        /* (drawn at a size: that is its viewport, when a viewBox fits in it or it has no full size of its own to scale from) */
        plutovg_rect_t fit_box = {0, 0, 0, 0};
        bool own_size = w.type != length_type_percent && h.type != length_type_percent && intrinsic_width > 0.f && intrinsic_height > 0.f;
        if(width > 0.f && height > 0.f && (!own_size || parse_view_box(document->root_element, ATTR_VIEW_BOX, &fit_box))) {
            intrinsic_width = width;
            intrinsic_height = height;
        }
        if(intrinsic_width <= 0.f || intrinsic_height <= 0.f) {
            plutovg_rect_t view_box = {0, 0, 0, 0};
            if(parse_view_box(document->root_element, ATTR_VIEW_BOX, &view_box)) {
                float intrinsic_ratio = view_box.w / view_box.h;
                if(intrinsic_width <= 0.f && intrinsic_height > 0.f) {
                    intrinsic_width = intrinsic_height * intrinsic_ratio;
                } else if(intrinsic_width > 0.f && intrinsic_height <= 0.f) {
                    intrinsic_height = intrinsic_width / intrinsic_ratio;
                } else {
                    intrinsic_width = view_box.w;
                    intrinsic_height = view_box.h;
                }
            } else {
                if(intrinsic_width == -1)
                    intrinsic_width = 300;
                if(intrinsic_height == -1) {
                    intrinsic_height = 150;
                }
            }
        }

        if(intrinsic_width <= 0.f || intrinsic_height <= 0.f)
            goto error;
        document->width = intrinsic_width;
        document->height = intrinsic_height;
        return document;
    }

error:
    plutosvg_document_destroy(document);
    return NULL;
}

static bool plutosvg_load_file(const char* filename, char** data, long* length)
{
    FILE* stream = fopen(filename, "rb");
    if(stream == NULL) {
        return false;
    }

    char* content = NULL;
    bool success = false;

    fseek(stream, 0, SEEK_END);
    long size = ftell(stream);
    if(size == -1L) {
        goto cleanup;
    }

    content = malloc(size);
    if(content == NULL) {
        goto cleanup;
    }

    fseek(stream, 0, SEEK_SET);
    if(fread(content, 1, size, stream) == size) {
        *data = content;
        *length = size;

        content = NULL;
        success = true;
    }

cleanup:
    fclose(stream);
    free(content);
    return success;
}

plutosvg_document_t* plutosvg_document_load_from_file(const char* filename, float width, float height)
{
    char* data = NULL;
    long length = 0L;
    if(!plutosvg_load_file(filename, &data, &length))
        return NULL;
    return plutosvg_document_load_from_data(data, length, width, height, free, data);
}

typedef enum render_mode {
    render_mode_painting,
    render_mode_clipping,
    render_mode_bounding
} render_mode_t;

typedef struct render_state {
    struct render_state* parent;
    const element_t* element;
    render_mode_t mode;
    float opacity;

    float view_width;
    float view_height;

    plutovg_matrix_t matrix;
    plutovg_rect_t extents;
} render_state_t;

#define INVALID_RECT PLUTOVG_MAKE_RECT(0, 0, -1, -1)
#define EMPTY_RECT PLUTOVG_MAKE_RECT(0, 0, 0, 0)

#define IS_INVALID_RECT(rect) ((rect).w < 0 || (rect).h < 0)
#define IS_EMPTY_RECT(rect) ((rect).w <= 0 || (rect).h <= 0)

/* (cyberbrowser) the element's own bounding box, its transform left out:
 * the fill box, or with its stroke the stroke box; while measuring,
 * t_bbox_of's transform is not applied and t_bbox_fill leaves strokes out */
static __thread const element_t* t_bbox_of;   /* (per thread: SVG images render off the main thread too) */
static __thread bool t_bbox_fill;
static bool element_box(const element_t* element, const render_state_t* parent, bool fill, plutovg_rect_t* out);

/* (cyberbrowser) transform-origin: one or two keywords or lengths, a
 * percentage of the reference box (transform-box: the view box, else the
 * element's fill or stroke box), into *ox, *oy */
static bool parse_transform_origin(const element_t* element, const render_state_t* state, float* ox, float* oy)
{
    const string_t* value = find_attribute(element, ATTR_TRANSFORM_ORIGIN, false);
    const string_t* tbox = find_attribute(element, ATTR_TRANSFORM_BOX, false);
    if(value == NULL && tbox == NULL)
        return false;
    float bx = 0.f, by = 0.f, bw = state->view_width, bh = state->view_height;
    bool fill_box = tbox && ((tbox->length == 8 && !strncmp(tbox->data, "fill-box", 8)) ||
                             (tbox->length == 11 && !strncmp(tbox->data, "content-box", 11)));
    bool stroke_box = tbox && tbox->length == 10 && (!strncmp(tbox->data, "stroke-box", 10) || !strncmp(tbox->data, "border-box", 10));
    if(fill_box || stroke_box) {
        bool fill = fill_box;
        plutovg_rect_t r;
        if(element_box(element, state, fill, &r)) { bx = r.x; by = r.y; bw = r.w; bh = r.h; }
    }
    /* (an SVG element's origin is 0 0 unless given: the box's corner) */
    if(value == NULL) {
        *ox = bx;
        *oy = by;
        return bx != 0.f || by != 0.f;
    }
    const char* it = value->data;
    const char* end = it + value->length;
    float v[2];
    int axis[2];   /* (-1 either, 0 across, 1 down) */
    int n = 0;
    while(it < end && n < 2) {
        while(it < end && (*it == ' ' || *it == ',')) ++it;
        if(it >= end)
            break;
        const char* w = it;
        while(it < end && *it != ' ' && *it != ',') ++it;
        size_t l = (size_t)(it - w);
        if(l == 4 && !strncmp(w, "left", 4)) { v[n] = 0.f; axis[n++] = 0; continue; }
        if(l == 5 && !strncmp(w, "right", 5)) { v[n] = 1.f; axis[n++] = 0; continue; }
        if(l == 3 && !strncmp(w, "top", 3)) { v[n] = 0.f; axis[n++] = 1; continue; }
        if(l == 6 && !strncmp(w, "bottom", 6)) { v[n] = 1.f; axis[n++] = 1; continue; }
        if(l == 6 && !strncmp(w, "center", 6)) { v[n] = 0.5f; axis[n++] = -1; continue; }
        length_t len = {0, length_type_fixed};
        const char* q = w;
        if(!parse_length_value(&q, it, &len, true))
            return false;
        /* (a length: as the box's, kept apart from the fractions by a flag) */
        v[n] = len.type == length_type_percent ? len.value / 100.f : len.value;
        axis[n++] = len.type == length_type_percent ? -3 : -2;   /* (-3 a percentage, -2 a length) */
    }
    /* (a vertical keyword then a length, a length then a horizontal one, or
     * two of one axis: invalid, as if not given) */
    if(n == 2 && ((axis[0] == 1 && axis[1] <= -2) || (axis[0] <= -2 && axis[1] == 0) ||
                  (axis[0] >= 0 && axis[0] == axis[1])))
        n = 0;
    if(n == 0) {
        *ox = bx;
        *oy = by;
        return bx != 0.f || by != 0.f;
    }
    float fx = 0.5f, fy = 0.5f, px = 0.f, py = 0.f;
    bool x_len = false, y_len = false;
    int first_axis = axis[0];
    bool swap = n == 2 && (first_axis == 1 || axis[1] == 0);
    for(int i = 0; i < n; ++i) {
        int k = swap ? n - 1 - i : i;
        bool is_y = (axis[k] == 1) || (axis[k] < 0 && i == 1) || (n == 1 && axis[k] == 1);
        if(axis[k] == 0) is_y = false;
        if(is_y) { if(axis[k] == -2) { py = v[k]; y_len = true; } else fy = v[k]; }
        else { if(axis[k] == -2) { px = v[k]; x_len = true; } else fx = v[k]; }
    }
    *ox = bx + (x_len ? px : fx * bw);
    *oy = by + (y_len ? py : fy * bh);
    return true;
}

/* (cyberbrowser) a CSS transform list (the css-transform attribute the
 * browser passes on: units, degrees, percentages of the reference box bw x
 * bh) into *m; false when it can't be read */
static bool parse_css_transform(const string_t* value, float bw, float bh, plutovg_matrix_t* m)
{
    plutovg_matrix_init_identity(m);
    const char* it = value->data;
    const char* end = it + value->length;
    while(it < end) {
        while(it < end && (*it == ' ' || *it == ',')) ++it;
        if(it >= end)
            break;
        const char* name = it;
        while(it < end && *it != '(') ++it;
        if(it >= end)
            return false;
        size_t nl = (size_t)(it - name);
        ++it;
        float a[6];
        char u[6][5];
        int n = 0;
        while(it < end && *it != ')') {
            while(it < end && (*it == ' ' || *it == ',')) ++it;
            if(it < end && *it == ')')
                break;
            if(n >= 6)
                return false;
            float v;
            if(!parse_float(&it, end, &v))
                return false;
            int k = 0;
            while(it < end && ((*it >= 'a' && *it <= 'z') || *it == '%') && k < 4) u[n][k++] = *it++;
            u[n][k] = 0;
            a[n++] = v;
        }
        if(it < end)
            ++it;
        #define TF_IS(s) (nl == sizeof(s) - 1 && !strncmp(name, s, nl))
        #define TF_LEN(i, base) (!strcmp(u[i], "%") ? a[i] * (base) / 100.f : a[i])
        #define TF_ANG(i) (!strcmp(u[i], "rad") ? a[i] * 180.f / PLUTOVG_PI : !strcmp(u[i], "turn") ? a[i] * 360.f : \
                           !strcmp(u[i], "grad") ? a[i] * 0.9f : a[i])
        plutovg_matrix_t f;
        plutovg_matrix_init_identity(&f);
        if(TF_IS("translate") && n >= 1)
            plutovg_matrix_init_translate(&f, TF_LEN(0, bw), n > 1 ? TF_LEN(1, bh) : 0.f);
        else if(TF_IS("translateX") && n == 1)
            plutovg_matrix_init_translate(&f, TF_LEN(0, bw), 0.f);
        else if(TF_IS("translateY") && n == 1)
            plutovg_matrix_init_translate(&f, 0.f, TF_LEN(0, bh));
        else if((TF_IS("rotate") || TF_IS("rotateZ")) && n == 1)
            plutovg_matrix_init_rotate(&f, TF_ANG(0) * PLUTOVG_PI / 180.f);
        else if(TF_IS("scale") && n >= 1)
            plutovg_matrix_init_scale(&f, a[0], n > 1 ? a[1] : a[0]);
        else if(TF_IS("scaleX") && n == 1)
            plutovg_matrix_init_scale(&f, a[0], 1.f);
        else if(TF_IS("scaleY") && n == 1)
            plutovg_matrix_init_scale(&f, 1.f, a[0]);
        else if(TF_IS("skewX") && n == 1)
            plutovg_matrix_init_shear(&f, TF_ANG(0) * PLUTOVG_PI / 180.f, 0.f);
        else if(TF_IS("skewY") && n == 1)
            plutovg_matrix_init_shear(&f, 0.f, TF_ANG(0) * PLUTOVG_PI / 180.f);
        else if(TF_IS("skew") && n >= 1)
            plutovg_matrix_init_shear(&f, TF_ANG(0) * PLUTOVG_PI / 180.f, n > 1 ? TF_ANG(1) * PLUTOVG_PI / 180.f : 0.f);
        else if(TF_IS("matrix") && n == 6)
            plutovg_matrix_init(&f, a[0], a[1], a[2], a[3], a[4], a[5]);
        else
            return false;
        #undef TF_IS
        #undef TF_LEN
        #undef TF_ANG
        /* (each function inside the ones before it) */
        plutovg_matrix_multiply(m, &f, m);
    }
    return true;
}

static void render_state_begin(const element_t* element, render_state_t* state, render_state_t* parent)
{
    state->parent = parent;
    state->element = element;
    state->mode = parent->mode;
    state->opacity = parent->opacity;
    state->matrix = parent->matrix;
    state->extents = INVALID_RECT;

    state->view_width = parent->view_width;
    state->view_height = parent->view_height;

    /* (a CSS transform the page gave it over its transform attribute: its
     * percentages of the reference box transform-box names) */
    const string_t* css_tf = element->parent && element != t_bbox_of ? find_attribute(element, ATTR_CSS_TRANSFORM, false) : NULL;
    bool css_ok = false;
    if(css_tf) {
        float bw = parent->view_width, bh = parent->view_height;
        const string_t* tbox = find_attribute(element, ATTR_TRANSFORM_BOX, false);
        if(tbox && !(tbox->length == 8 && !strncmp(tbox->data, "view-box", 8))) {
            plutovg_rect_t r;
            bool fill = (tbox->length == 8 && tbox->data[0] == 'f') || tbox->data[0] == 'c';
            if(element_box(element, parent, fill, &r)) { bw = r.w; bh = r.h; }
        }
        css_ok = parse_css_transform(css_tf, bw, bh, &state->matrix);
        if(!css_ok)
            state->matrix = parent->matrix;
    }
    /* (cyberbrowser) offset-path's motion: the anchor (the transform origin) put at the
     * path point, turned there, after the element's own transform */
    const string_t* motion = element->parent && element != t_bbox_of ? find_attribute(element, ATTR_CYBER_MOTION, false) : NULL;
    float mv[7] = { 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f };
    int nmv = 0;
    if(motion) {
        const char* mi = motion->data;
        const char* me = mi + motion->length;
        while(nmv < 7 && mi < me) {
            while(mi < me && *mi == ' ') ++mi;
            if(mi >= me || !parse_float(&mi, me, &mv[nmv]))
                break;
            ++nmv;
        }
        if(nmv != 3 && nmv != 7)
            motion = NULL;
    }
    if(motion) {
        plutovg_matrix_t c = state->matrix;
        if(!css_ok && !parse_transform(element, ATTR_TRANSFORM, &c))
            plutovg_matrix_init_identity(&c);
        if(!css_ok && find_attribute(element, ATTR_TRANSFORM, false) == NULL)
            plutovg_matrix_init_identity(&c);
        float ox = 0.f, oy = 0.f;
        parse_transform_origin(element, parent, &ox, &oy);
        /* (offset-anchor: a place in the reference box, else the origin) */
        float ax = ox, ay = oy;
        if(nmv == 7) {
            float bx = 0.f, by = 0.f, bw = parent->view_width, bh = parent->view_height;
            const string_t* tb = find_attribute(element, ATTR_TRANSFORM_BOX, false);
            if(tb && !(tb->length == 8 && !strncmp(tb->data, "view-box", 8))) {
                plutovg_rect_t rb;
                bool fill = (tb->length == 8 && tb->data[0] == 'f') || tb->data[0] == 'c';
                if(element_box(element, parent, fill, &rb)) { bx = rb.x; by = rb.y; bw = rb.w; bh = rb.h; }
            }
            ax = bx + mv[3] * bw + mv[4];
            ay = by + mv[5] * bh + mv[6];
        }
        plutovg_matrix_t m, r, t;
        plutovg_matrix_init_translate(&m, -ox, -oy);
        plutovg_matrix_multiply(&m, &m, &c);
        plutovg_matrix_init_translate(&t, ox - ax, oy - ay);
        plutovg_matrix_multiply(&m, &m, &t);
        plutovg_matrix_init_rotate(&r, mv[2] * PLUTOVG_PI / 180.f);
        plutovg_matrix_multiply(&m, &m, &r);
        plutovg_matrix_init_translate(&t, mv[0], mv[1]);
        plutovg_matrix_multiply(&m, &m, &t);
        plutovg_matrix_multiply(&state->matrix, &m, &parent->matrix);
    } else if(element->parent && element != t_bbox_of && (css_ok || parse_transform(element, ATTR_TRANSFORM, &state->matrix))) {
        float ox, oy;
        if(parse_transform_origin(element, parent, &ox, &oy)) {
            /* (about the origin: there, the transform, back) */
            plutovg_matrix_t m;
            plutovg_matrix_init_translate(&m, -ox, -oy);
            plutovg_matrix_multiply(&m, &m, &state->matrix);
            plutovg_matrix_translate(&m, 0, 0);
            plutovg_matrix_t back;
            plutovg_matrix_init_translate(&back, ox, oy);
            plutovg_matrix_multiply(&state->matrix, &m, &back);
        }
        plutovg_matrix_multiply(&state->matrix, &state->matrix, &parent->matrix);
    }
    if(state->mode == render_mode_painting) {
        if(parse_number(element, ATTR_OPACITY, &state->opacity, true, false)) {
            state->opacity *= parent->opacity;
        }
    }
}

static void render_state_end(render_state_t* state)
{
    if(state->mode == render_mode_painting)
        return;
    if(IS_INVALID_RECT(state->extents)) {
        return;
    }

    plutovg_matrix_t matrix;
    plutovg_matrix_invert(&state->parent->matrix, &matrix);
    plutovg_matrix_multiply(&matrix, &state->matrix, &matrix);

    plutovg_rect_t extents;
    plutovg_matrix_map_rect(&matrix, &state->extents, &extents);
    if(IS_INVALID_RECT(state->parent->extents)) {
        state->parent->extents = extents;
        return;
    }

    float l = MIN(state->parent->extents.x, extents.x);
    float t = MIN(state->parent->extents.y, extents.y);
    float r = MAX(state->parent->extents.x + state->parent->extents.w, extents.x + extents.w);
    float b = MAX(state->parent->extents.y + state->parent->extents.h, extents.y + extents.h);

    state->parent->extents.x = l;
    state->parent->extents.y = t;
    state->parent->extents.w = r - l;
    state->parent->extents.h = b - t;
}

static bool has_cycle_reference(const render_state_t* state, const element_t* element)
{
    do {
        if(element == state->element)
            return true;
        state = state->parent;
    } while(state);
    return false;
}

typedef struct {
    const plutosvg_document_t* document;
    plutovg_canvas_t* canvas;
    const plutovg_color_t* current_color;
    plutosvg_palette_func_t palette_func;
    void* closure;
    int depth;
} render_context_t;

static float resolve_length(const render_state_t* state, const length_t* length, char mode)
{
    float maximum = 0.f;
    if(length->type == length_type_percent) {
        if(mode == 'x') {
            maximum = state->view_width;
        } else if(mode == 'y') {
            maximum = state->view_height;
        } else if(mode == 'o') {
            maximum = hypotf(state->view_width, state->view_height) / PLUTOVG_SQRT2;
        }
    }

    return convert_length(length, maximum);
}

static element_t* find_element(const plutosvg_document_t* document, const string_t* id)
{
    if(document->id_cache && id->length > 0)
        return hashmap_get(document->id_cache, id->data, id->length);
    return NULL;
}

static element_t* resolve_href(const plutosvg_document_t* document, const element_t* element)
{
    const string_t* value = find_attribute(element, ATTR_HREF, false);
    if(value && value->length > 1 && value->data[0] == '#') {
        string_t id = {value->data + 1, value->length - 1};
        return find_element(document, &id);
    }

    return NULL;
}

static plutovg_color_t convert_color(const color_t* color)
{
    plutovg_color_t value;
    plutovg_color_init_argb32(&value, color->value);
    return value;
}

static plutovg_color_t resolve_current_color(render_context_t* context, const element_t* element)
{
    color_t color = {color_type_current};
    parse_color(element, ATTR_COLOR, &color, true);
    if(color.type == color_type_fixed)
        return convert_color(&color);
    if(element->parent == NULL) {
        if(context->current_color)
            return *context->current_color;
        return PLUTOVG_BLACK_COLOR;
    }

    return resolve_current_color(context, element->parent);
}

static plutovg_color_t resolve_color(render_context_t* context, const element_t* element, const color_t* color)
{
    if(color->type == color_type_fixed)
        return convert_color(color);
    return resolve_current_color(context, element);
}

#define MAX_STOPS 64

typedef struct {
    plutovg_gradient_stop_t data[MAX_STOPS];
    size_t size;
} gradient_stop_array_t;

static void resolve_gradient_stops(render_context_t* context, const element_t* element, gradient_stop_array_t* stops)
{
    const element_t* child = element->first_child;
    while(child && stops->size < MAX_STOPS) {
        if(child->id == TAG_STOP) {
            float offset = 0.f;
            float stop_opacity = 1.f;
            color_t stop_color = {color_type_fixed, 0xFF000000};

            parse_number(child, ATTR_OFFSET, &offset, true, false);
            parse_number(child, ATTR_STOP_OPACITY, &stop_opacity, true, false);
            parse_color(child, ATTR_STOP_COLOR, &stop_color, false);

            stops->data[stops->size].offset = offset;
            stops->data[stops->size].color = resolve_color(context, child, &stop_color);
            stops->data[stops->size].color.a *= stop_opacity;
            stops->size += 1;
        }

        child = child->next_sibling;
    }
}

static float resolve_gradient_length(const render_state_t* state, const length_t* length, units_type_t units, char mode)
{
    if(units == units_type_user_space_on_use)
        return resolve_length(state, length, mode);
    return convert_length(length, 1.f);
}

typedef struct {
    const element_t* units;
    const element_t* spread;
    const element_t* transform;
    const element_t* stops;
} gradient_attributes_t;

static void collect_gradient_attributes(const element_t* element, gradient_attributes_t* attributes)
{
    if(attributes->units == NULL && has_attribute(element, ATTR_GRADIENT_UNITS))
        attributes->units = element;
    if(attributes->spread == NULL && has_attribute(element, ATTR_SPREAD_METHOD))
        attributes->spread = element;
    if(attributes->transform == NULL && has_attribute(element, ATTR_GRADIENT_TRANSFORM))
        attributes->transform = element;
    if(attributes->stops == NULL) {
        for(const element_t* child = element->first_child; child; child = child->next_sibling) {
            if(child->id == TAG_STOP) {
                attributes->stops = element;
                break;
            }
        }
    }
}

static void fill_gradient_attributes(const element_t* element, gradient_attributes_t* attributes)
{
    if(attributes->units == NULL) attributes->units = element;
    if(attributes->spread == NULL) attributes->spread = element;
    if(attributes->transform == NULL) attributes->transform = element;
    if(attributes->stops == NULL) {
        attributes->stops = element;
    }
}

static void resolve_gradient_attributes(render_context_t* context, const render_state_t* state, const gradient_attributes_t* attributes, units_type_t* units, plutovg_spread_method_t* spread, plutovg_matrix_t* transform, gradient_stop_array_t* stops)
{
    parse_units_type(attributes->units, ATTR_GRADIENT_UNITS, units);
    parse_spread_method(attributes->spread, ATTR_SPREAD_METHOD, spread);
    parse_transform(attributes->transform, ATTR_GRADIENT_TRANSFORM, transform);
    resolve_gradient_stops(context, attributes->stops, stops);
    if(*units == units_type_object_bounding_box) {
        plutovg_matrix_t matrix;
        plutovg_matrix_init_translate(&matrix, state->extents.x, state->extents.y);
        plutovg_matrix_scale(&matrix, state->extents.w, state->extents.h);
        plutovg_matrix_multiply(transform, transform, &matrix);
    }
}

typedef struct {
    gradient_attributes_t base;
    const element_t* x1;
    const element_t* y1;
    const element_t* x2;
    const element_t* y2;
} linear_gradient_attributes_t;

#define MAX_GRADIENT_DEPTH 128

static bool apply_linear_gradient(render_state_t* state, render_context_t* context, const element_t* element)
{
    linear_gradient_attributes_t attributes = {0};
    const element_t* current = element;
    for(int i = 0; i < MAX_GRADIENT_DEPTH; ++i) {
        collect_gradient_attributes(current, &attributes.base);
        if(current->id == TAG_LINEAR_GRADIENT) {
            if(attributes.x1 == NULL && has_attribute(current, ATTR_X1))
                attributes.x1 = current;
            if(attributes.y1 == NULL && has_attribute(current, ATTR_Y1))
                attributes.y1 = current;
            if(attributes.x2 == NULL && has_attribute(current, ATTR_X2))
                attributes.x2 = current;
            if(attributes.y2 == NULL && has_attribute(current, ATTR_Y2)) {
                attributes.y2 = current;
            }
        }

        const element_t* ref = resolve_href(context->document, current);
        if(ref == NULL || !(ref->id == TAG_LINEAR_GRADIENT || ref->id == TAG_RADIAL_GRADIENT))
            break;
        current = ref;
    }

    if(attributes.base.stops == NULL)
        return false;
    fill_gradient_attributes(element, &attributes.base);
    if(attributes.x1 == NULL) attributes.x1 = element;
    if(attributes.y1 == NULL) attributes.y1 = element;
    if(attributes.x2 == NULL) attributes.x2 = element;
    if(attributes.y2 == NULL) attributes.y2 = element;

    units_type_t units = units_type_object_bounding_box;
    plutovg_spread_method_t spread = PLUTOVG_SPREAD_METHOD_PAD;
    plutovg_matrix_t transform = PLUTOVG_IDENTITY_MATRIX;
    gradient_stop_array_t stops = {0};

    resolve_gradient_attributes(context, state, &attributes.base, &units, &spread, &transform, &stops);

    length_t x1 = {0, length_type_fixed};
    length_t y1 = {0, length_type_fixed};
    length_t x2 = {100, length_type_percent};
    length_t y2 = {0, length_type_fixed};

    parse_length(attributes.x1, ATTR_X1, &x1, true, false);
    parse_length(attributes.y1, ATTR_Y1, &y1, true, false);
    parse_length(attributes.x2, ATTR_X2, &x2, true, false);
    parse_length(attributes.y2, ATTR_Y2, &y2, true, false);

    float _x1 = resolve_gradient_length(state, &x1, units, 'x');
    float _y1 = resolve_gradient_length(state, &y1, units, 'y');
    float _x2 = resolve_gradient_length(state, &x2, units, 'x');
    float _y2 = resolve_gradient_length(state, &y2, units, 'y');

    plutovg_canvas_set_linear_gradient(context->canvas, _x1, _y1, _x2, _y2, spread, stops.data, stops.size, &transform);
    return true;
}

typedef struct {
    gradient_attributes_t base;
    const element_t* cx;
    const element_t* cy;
    const element_t* r;
    const element_t* fx;
    const element_t* fy;
} radial_gradient_attributes_t;

static bool apply_radial_gradient(render_state_t* state, render_context_t* context, const element_t* element)
{
    radial_gradient_attributes_t attributes = {0};
    const element_t* current = element;
    for(int i = 0; i < MAX_GRADIENT_DEPTH; ++i) {
        collect_gradient_attributes(current, &attributes.base);
        if(current->id == TAG_RADIAL_GRADIENT) {
            if(attributes.cx == NULL && has_attribute(current, ATTR_CX))
                attributes.cx = current;
            if(attributes.cy == NULL && has_attribute(current, ATTR_CY))
                attributes.cy = current;
            if(attributes.r == NULL && has_attribute(current, ATTR_R))
                attributes.r = current;
            if(attributes.fx == NULL && has_attribute(current, ATTR_FX))
                attributes.fx = current;
            if(attributes.fy == NULL && has_attribute(current, ATTR_FY)) {
                attributes.fy = current;
            }
        }

        const element_t* ref = resolve_href(context->document, current);
        if(ref == NULL || !(ref->id == TAG_LINEAR_GRADIENT || ref->id == TAG_RADIAL_GRADIENT))
            break;
        current = ref;
    }

    if(attributes.base.stops == NULL)
        return false;
    fill_gradient_attributes(element, &attributes.base);
    if(attributes.cx == NULL) attributes.cx = element;
    if(attributes.cy == NULL) attributes.cy = element;
    if(attributes.r == NULL) attributes.r = element;

    units_type_t units = units_type_object_bounding_box;
    plutovg_spread_method_t spread = PLUTOVG_SPREAD_METHOD_PAD;
    plutovg_matrix_t transform = PLUTOVG_IDENTITY_MATRIX;
    gradient_stop_array_t stops = {0};

    resolve_gradient_attributes(context, state, &attributes.base, &units, &spread, &transform, &stops);

    length_t cx = {50, length_type_percent};
    length_t cy = {50, length_type_percent};
    length_t r = {50, length_type_percent};
    length_t fx = {50, length_type_percent};
    length_t fy = {50, length_type_percent};

    parse_length(attributes.cx, ATTR_CX, &cx, true, false);
    parse_length(attributes.cy, ATTR_CY, &cy, true, false);
    parse_length(attributes.r, ATTR_R, &r, false, false);

    if(attributes.fx) {
        parse_length(attributes.fx, ATTR_FX, &fx, true, false);
    } else {
        parse_length(attributes.cx, ATTR_CX, &fx, true, false);
    }

    if(attributes.fy) {
        parse_length(attributes.fy, ATTR_FY, &fy, true, false);
    } else {
        parse_length(attributes.cy, ATTR_CY, &fy, true, false);
    }

    float _cx = resolve_gradient_length(state, &cx, units, 'x');
    float _cy = resolve_gradient_length(state, &cy, units, 'y');
    float _r = resolve_gradient_length(state, &r, units, 'o');
    float _fx = resolve_gradient_length(state, &fx, units, 'x');
    float _fy = resolve_gradient_length(state, &fy, units, 'y');

    plutovg_canvas_set_radial_gradient(context->canvas, _cx, _cy, _r, _fx, _fy, 0.f, spread, stops.data, stops.size, &transform);
    return true;
}

/* <pattern> (cyberbrowser): its tile drawn once into a surface at the
 * paint's scale, the shape filled with it tiled.  Attributes from the
 * pattern itself, the content from the first in its href chain that has
 * any. */
static void render_children(const element_t* element, render_context_t* context, render_state_t* state);

static bool apply_pattern(render_state_t* state, render_context_t* context, const element_t* element)
{
    const element_t* content = element;
    for(int i = 0; i < 16 && content && content->first_child == NULL; ++i) {
        const element_t* ref = resolve_href(context->document, content);
        if(ref == NULL || ref->id != TAG_PATTERN)
            break;
        content = ref;
    }
    if(content == NULL || content->first_child == NULL)
        return false;

    units_type_t units = units_type_object_bounding_box;
    units_type_t content_units = units_type_user_space_on_use;
    parse_units_type(element, ATTR_PATTERN_UNITS, &units);
    parse_units_type(element, ATTR_PATTERN_CONTENT_UNITS, &content_units);
    plutovg_matrix_t pattern_transform = PLUTOVG_IDENTITY_MATRIX;
    parse_transform(element, ATTR_PATTERN_TRANSFORM, &pattern_transform);

    length_t x = {0, length_type_fixed};
    length_t y = {0, length_type_fixed};
    length_t w = {0, length_type_fixed};
    length_t h = {0, length_type_fixed};
    parse_length(element, ATTR_X, &x, true, false);
    parse_length(element, ATTR_Y, &y, true, false);
    parse_length(element, ATTR_WIDTH, &w, false, false);
    parse_length(element, ATTR_HEIGHT, &h, false, false);

    float px, py, pw, ph;
    if(units == units_type_user_space_on_use) {
        px = resolve_length(state, &x, 'x');
        py = resolve_length(state, &y, 'y');
        pw = resolve_length(state, &w, 'x');
        ph = resolve_length(state, &h, 'y');
    } else {
        px = state->extents.x + convert_length(&x, 1.f) * state->extents.w;
        py = state->extents.y + convert_length(&y, 1.f) * state->extents.h;
        pw = convert_length(&w, 1.f) * state->extents.w;
        ph = convert_length(&h, 1.f) * state->extents.h;
    }
    if(pw <= 0.f || ph <= 0.f)
        return false;

    /* (the tile at the scale the shape is drawn: the matrices' own) */
    plutovg_matrix_t full;
    plutovg_matrix_multiply(&full, &pattern_transform, &state->matrix);
    float sx = sqrtf(full.a * full.a + full.b * full.b), sy = sqrtf(full.c * full.c + full.d * full.d);
    if(sx <= 0.f) sx = 1.f;
    if(sy <= 0.f) sy = 1.f;
    int tw = (int)ceilf(pw * sx), th = (int)ceilf(ph * sy);
    if(tw <= 0 || th <= 0 || tw > 4096 || th > 4096)
        return false;
    plutovg_surface_t* surface = plutovg_surface_create(tw, th);
    if(surface == NULL)
        return false;
    plutovg_canvas_t* canvas = plutovg_canvas_create(surface);

    render_context_t tile_context = *context;
    tile_context.canvas = canvas;
    render_state_t tile_state;
    tile_state.parent = NULL;
    tile_state.element = content;
    tile_state.mode = render_mode_painting;
    tile_state.opacity = 1.f;
    tile_state.extents = INVALID_RECT;
    tile_state.view_width = state->view_width;
    tile_state.view_height = state->view_height;
    plutovg_matrix_init_scale(&tile_state.matrix, (float)tw / pw, (float)th / ph);
    if(content_units == units_type_object_bounding_box)
        plutovg_matrix_scale(&tile_state.matrix, state->extents.w, state->extents.h);
    /* (the shape being painted keeps its path in the document's: kept aside meanwhile) */
    plutovg_path_t* held = plutovg_path_clone(context->document->path);
    render_children(content, &tile_context, &tile_state);
    plutovg_canvas_destroy(canvas);
    plutovg_path_reset(context->document->path);
    plutovg_path_add_path(context->document->path, held, NULL);
    plutovg_path_destroy(held);

    /* (texture pixels to the user space: the tile's corner and size, then the pattern's transform) */
    plutovg_matrix_t matrix;
    plutovg_matrix_init_translate(&matrix, px, py);
    plutovg_matrix_scale(&matrix, pw / (float)tw, ph / (float)th);
    plutovg_matrix_multiply(&matrix, &matrix, &pattern_transform);
    plutovg_canvas_set_texture(context->canvas, surface, PLUTOVG_TEXTURE_TYPE_TILED, 1.f, &matrix);
    plutovg_surface_destroy(surface);
    return true;
}

static bool apply_paint(render_state_t* state, render_context_t* context, const paint_t* paint)
{
    if(paint->type == paint_type_none)
        return false;
    if(paint->type == paint_type_color) {
        plutovg_color_t color = resolve_color(context, state->element, &paint->color);
        plutovg_canvas_set_color(context->canvas, &color);
        return true;
    }

    if(paint->type == paint_type_var) {
        plutovg_color_t color;
        if(context->palette_func == NULL || !context->palette_func(context->closure, paint->id.data, paint->id.length, &color))
            color = resolve_color(context, state->element, &paint->color);
        plutovg_canvas_set_color(context->canvas, &color);
        return true;
    }

    const element_t* ref = find_element(context->document, &paint->id);
    if(ref == NULL) {
        plutovg_color_t color = resolve_color(context, state->element, &paint->color);
        plutovg_canvas_set_color(context->canvas, &color);
        return true;
    }

    if(ref->id == TAG_LINEAR_GRADIENT)
        return apply_linear_gradient(state, context, ref);
    if(ref->id == TAG_RADIAL_GRADIENT)
        return apply_radial_gradient(state, context, ref);
    if(ref->id == TAG_PATTERN)
        return apply_pattern(state, context, ref);
    return false;
}

static void draw_shape(const element_t* element, render_context_t* context, render_state_t* state)
{
    paint_t stroke = {paint_type_none};
    parse_paint(element, ATTR_STROKE, &stroke);

    length_t stroke_width = {1.f, length_type_fixed};
    plutovg_line_cap_t line_cap = PLUTOVG_LINE_CAP_BUTT;
    plutovg_line_join_t line_join = PLUTOVG_LINE_JOIN_MITER;
    float miter_limit = 4.f;

    if(stroke.type > paint_type_none) {
        parse_length(element, ATTR_STROKE_WIDTH, &stroke_width, false, true);
        parse_line_cap(element, ATTR_STROKE_LINECAP, &line_cap);
        parse_line_join(element, ATTR_STROKE_LINEJOIN, &line_join);
        parse_number(element, ATTR_STROKE_MITERLIMIT, &miter_limit, false, true);
    }

    /* (cyberbrowser) vector-effect: non-scaling-stroke: stroked on the device's pixels */
    const string_t* ve_ = find_attribute(element, ATTR_VECTOR_EFFECT, false);
    bool non_scaling = ve_ && ve_->length == 18 && !strncmp(ve_->data, "non-scaling-stroke", 18);
    if(state->mode == render_mode_bounding) {
        if(stroke.type == paint_type_none || t_bbox_fill || non_scaling)
            return;
        float line_width = resolve_length(state, &stroke_width, 'o');
        float cap_limit = line_width / 2.f;
        if(line_cap == PLUTOVG_LINE_CAP_SQUARE)
            cap_limit *= PLUTOVG_SQRT2;
        float join_limit = line_width / 2.f;
        if(line_join == PLUTOVG_LINE_JOIN_MITER) {
            join_limit *= miter_limit;
        }

        float delta = MAX(cap_limit, join_limit);
        /* (cyberbrowser) a rect: right-angled corners reach half the width out, its stroke box's edge */
        if(element->id == TAG_RECT)
            delta = line_width / 2.f;
        state->extents.x -= delta;
        state->extents.y -= delta;
        state->extents.w += delta * 2.f;
        state->extents.h += delta * 2.f;
        return;
    }

    paint_t fill = {paint_type_color, {color_type_fixed, 0xFF000000}};
    parse_paint(element, ATTR_FILL, &fill);

    if(apply_paint(state, context, &fill)) {
        float fill_opacity = 1.f;
        parse_number(element, ATTR_FILL_OPACITY, &fill_opacity, true, true);

        plutovg_fill_rule_t fill_rule = PLUTOVG_FILL_RULE_NON_ZERO;
        parse_fill_rule(element, ATTR_FILL_RULE, &fill_rule);

        plutovg_canvas_set_fill_rule(context->canvas, fill_rule);
        plutovg_canvas_set_opacity(context->canvas, fill_opacity * state->opacity);
        plutovg_canvas_set_matrix(context->canvas, &state->matrix);
        plutovg_canvas_fill_path(context->canvas, context->document->path);
    }

    if(apply_paint(state, context, &stroke)) {
        float stroke_opacity = 1.f;
        parse_number(element, ATTR_STROKE_OPACITY, &stroke_opacity, true, true);

        length_t dash_offset = {0.f, length_type_fixed};
        parse_length(element, ATTR_STROKE_DASHOFFSET, &dash_offset, false, true);

        stroke_dash_array_t dash_array = {0};
        parse_dash_array(element, ATTR_STROKE_DASHARRAY, &dash_array);

        float dashes[MAX_DASHES];
        for(int i = 0; i < dash_array.size; ++i) {
            dashes[i] = resolve_length(state, dash_array.data + i, 'o');
        }

        plutovg_canvas_set_dash_offset(context->canvas, resolve_length(state, &dash_offset, 'o'));
        plutovg_canvas_set_dash_array(context->canvas, dashes, dash_array.size);

        plutovg_canvas_set_line_width(context->canvas, resolve_length(state, &stroke_width, 'o'));
        plutovg_canvas_set_line_cap(context->canvas, line_cap);
        plutovg_canvas_set_line_join(context->canvas, line_join);
        plutovg_canvas_set_miter_limit(context->canvas, miter_limit);
        plutovg_canvas_set_opacity(context->canvas, stroke_opacity * state->opacity);
        if(non_scaling) {
            plutovg_path_t* dp = plutovg_path_clone(context->document->path);
            if(dp) {
                plutovg_matrix_t id_;
                plutovg_matrix_init_identity(&id_);
                plutovg_path_transform(dp, &state->matrix);
                plutovg_canvas_set_matrix(context->canvas, &id_);
                plutovg_canvas_stroke_path(context->canvas, dp);
                plutovg_path_destroy(dp);
                return;
            }
        }
        plutovg_canvas_set_matrix(context->canvas, &state->matrix);
        plutovg_canvas_stroke_path(context->canvas, context->document->path);
    }
}

static bool is_display_none(const element_t* element)
{
    display_t display = display_inline;
    parse_display(element, ATTR_DISPLAY, &display);
    return display == display_none;
}

static bool is_visibility_hidden(const element_t* element)
{
    visibility_t visibility = visibility_visible;
    parse_visibility(element, ATTR_VISIBILITY, &visibility);
    return visibility != visibility_visible;
}

static void render_element(const element_t* element, render_context_t* context, render_state_t* state);
static void render_children(const element_t* element, render_context_t* context, render_state_t* state);

static void apply_view_transform(render_state_t* state, float width, float height)
{
    plutovg_rect_t view_box = {0, 0, 0, 0};
    if(!parse_view_box(state->element, ATTR_VIEW_BOX, &view_box))
        return;
    view_position_t position = {view_align_x_mid_y_mid, view_scale_meet};
    parse_view_position(state->element, ATTR_PRESERVE_ASPECT_RATIO, &position);
    float scale_x = width / view_box.w;
    float scale_y = height / view_box.h;
    if(position.align == view_align_none) {
        plutovg_matrix_scale(&state->matrix, scale_x, scale_y);
        plutovg_matrix_translate(&state->matrix, -view_box.x, -view_box.y);
    } else {
        float scale = (position.scale == view_scale_meet) ? MIN(scale_x, scale_y) : MAX(scale_x, scale_y);
        float offset_x = -view_box.x * scale;
        float offset_y = -view_box.y * scale;
        float view_width = view_box.w * scale;
        float view_height = view_box.h * scale;
        switch(position.align) {
        case view_align_x_mid_y_min:
        case view_align_x_mid_y_mid:
        case view_align_x_mid_y_max:
            offset_x += (width - view_width) * 0.5f;
            break;
        case view_align_x_max_y_min:
        case view_align_x_max_y_mid:
        case view_align_x_max_y_max:
            offset_x += (width - view_width);
            break;
        default:
            break;
        }

        switch(position.align) {
        case view_align_x_min_y_mid:
        case view_align_x_mid_y_mid:
        case view_align_x_max_y_mid:
            offset_y += (height - view_height) * 0.5f;
            break;
        case view_align_x_min_y_max:
        case view_align_x_mid_y_max:
        case view_align_x_max_y_max:
            offset_y += (height - view_height);
            break;
        default:
            break;
        }

        plutovg_matrix_translate(&state->matrix, offset_x, offset_y);
        plutovg_matrix_scale(&state->matrix, scale, scale);
    }

    state->view_width = view_box.w;
    state->view_height = view_box.h;
}

static void render_symbol(const element_t* element, render_context_t* context, render_state_t* state, float x, float y, float width, float height)
{
    if(width <= 0.f || height <= 0.f || is_display_none(element))
        return;
    render_state_t new_state;
    render_state_begin(element, &new_state, state);

    new_state.view_width = width;
    new_state.view_height = height;
    plutovg_matrix_translate(&new_state.matrix, x, y);

    apply_view_transform(&new_state, width, height);
    render_children(element, context, &new_state);
    render_state_end(&new_state);
}

static void render_svg(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(element->parent == NULL) {
        render_symbol(element, context, state, 0.f, 0.f, context->document->width, context->document->height);
        return;
    }

    length_t x = {0, length_type_fixed};
    length_t y = {0, length_type_fixed};

    length_t w = {100, length_type_percent};
    length_t h = {100, length_type_percent};

    parse_length(element, ATTR_X, &x, true, false);
    parse_length(element, ATTR_Y, &y, true, false);
    parse_length(element, ATTR_WIDTH, &w, false, false);
    parse_length(element, ATTR_HEIGHT, &h, false, false);

    float _x = resolve_length(state, &x, 'x');
    float _y = resolve_length(state, &y, 'y');
    float _w = resolve_length(state, &w, 'x');
    float _h = resolve_length(state, &h, 'y');
    render_symbol(element, context, state, _x, _y, _w, _h);
}

static void render_use(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(is_display_none(element) || has_cycle_reference(state, element))
        return;
    element_t* ref = resolve_href(context->document, element);
    if(ref == NULL)
        return;
    length_t x = {0, length_type_fixed};
    length_t y = {0, length_type_fixed};

    parse_length(element, ATTR_X, &x, true, false);
    parse_length(element, ATTR_Y, &y, true, false);

    float _x = resolve_length(state, &x, 'x');
    float _y = resolve_length(state, &y, 'y');

    render_state_t new_state;
    render_state_begin(element, &new_state, state);
    plutovg_matrix_translate(&new_state.matrix, _x, _y);

    const element_t* parent = ref->parent;
    ref->parent = (element_t*)(element);
    if(ref->id == TAG_SVG || ref->id == TAG_SYMBOL) {
        render_svg(ref, context, &new_state);
    } else {
        render_element(ref, context, &new_state);
    }

    ref->parent = (element_t*)(parent);
    render_state_end(&new_state);
}

static void render_g(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(is_display_none(element))
        return;
    render_state_t new_state;
    render_state_begin(element, &new_state, state);
    render_children(element, context, &new_state);
    render_state_end(&new_state);
}

static void render_line(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(is_display_none(element) || (state->mode == render_mode_painting && is_visibility_hidden(element)))
        return;
    length_t x1 = {0, length_type_fixed};
    length_t y1 = {0, length_type_fixed};
    length_t x2 = {0, length_type_fixed};
    length_t y2 = {0, length_type_fixed};

    parse_length(element, ATTR_X1, &x1, true, false);
    parse_length(element, ATTR_Y1, &y1, true, false);
    parse_length(element, ATTR_X2, &x2, true, false);
    parse_length(element, ATTR_Y2, &y2, true, false);

    float _x1 = resolve_length(state, &x1, 'x');
    float _y1 = resolve_length(state, &y1, 'y');
    float _x2 = resolve_length(state, &x2, 'x');
    float _y2 = resolve_length(state, &y2, 'y');

    render_state_t new_state;
    render_state_begin(element, &new_state, state);

    new_state.extents.x = MIN(_x1, _x2);
    new_state.extents.y = MIN(_y1, _y2);
    new_state.extents.w = fabsf(_x2 - _x1);
    new_state.extents.h = fabsf(_y2 - _y1);

    plutovg_path_reset(context->document->path);
    plutovg_path_move_to(context->document->path, _x1, _y1);
    plutovg_path_line_to(context->document->path, _x2, _y2);
    draw_shape(element, context, &new_state);
    render_state_end(&new_state);
}

static void render_ellipse(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(is_display_none(element) || (state->mode == render_mode_painting && is_visibility_hidden(element)))
        return;
    length_t rx = {0, length_type_fixed};
    length_t ry = {0, length_type_fixed};

    parse_length(element, ATTR_RX, &rx, false, false);
    parse_length(element, ATTR_RY, &ry, false, false);
    if(is_length_zero(rx) || is_length_zero(ry))
        return;
    length_t cx = {0, length_type_fixed};
    length_t cy = {0, length_type_fixed};

    parse_length(element, ATTR_CX, &cx, true, false);
    parse_length(element, ATTR_CY, &cy, true, false);

    float _cx = resolve_length(state, &cx, 'x');
    float _cy = resolve_length(state, &cy, 'y');
    float _rx = resolve_length(state, &rx, 'x');
    float _ry = resolve_length(state, &ry, 'y');

    render_state_t new_state;
    render_state_begin(element, &new_state, state);

    new_state.extents.x = _cx - _rx;
    new_state.extents.y = _cy - _ry;
    new_state.extents.w = _rx + _rx;
    new_state.extents.h = _ry + _ry;

    plutovg_path_reset(context->document->path);
    plutovg_path_add_ellipse(context->document->path, _cx, _cy, _rx, _ry);
    draw_shape(element, context, &new_state);
    render_state_end(&new_state);
}

static void render_circle(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(is_display_none(element) || (state->mode == render_mode_painting && is_visibility_hidden(element)))
        return;
    length_t r = {0, length_type_fixed};
    parse_length(element, ATTR_R, &r, false, false);
    if(is_length_zero(r))
        return;
    length_t cx = {0, length_type_fixed};
    length_t cy = {0, length_type_fixed};

    parse_length(element, ATTR_CX, &cx, true, false);
    parse_length(element, ATTR_CY, &cy, true, false);

    float _cx = resolve_length(state, &cx, 'x');
    float _cy = resolve_length(state, &cy, 'y');
    float _r = resolve_length(state, &r, 'o');

    render_state_t new_state;
    render_state_begin(element, &new_state, state);

    new_state.extents.x = _cx - _r;
    new_state.extents.y = _cy - _r;
    new_state.extents.w = _r + _r;
    new_state.extents.h = _r + _r;

    plutovg_path_reset(context->document->path);
    plutovg_path_add_circle(context->document->path, _cx, _cy, _r);
    draw_shape(element, context, &new_state);
    render_state_end(&new_state);
}

static void render_rect(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(is_display_none(element) || (state->mode == render_mode_painting && is_visibility_hidden(element)))
        return;
    length_t w = {0, length_type_fixed};
    length_t h = {0, length_type_fixed};

    parse_length(element, ATTR_WIDTH, &w, false, false);
    parse_length(element, ATTR_HEIGHT, &h, false, false);
    if(is_length_zero(w) || is_length_zero(h))
        return;
    length_t x = {0, length_type_fixed};
    length_t y = {0, length_type_fixed};

    parse_length(element, ATTR_X, &x, true, false);
    parse_length(element, ATTR_Y, &y, true, false);

    float _x = resolve_length(state, &x, 'x');
    float _y = resolve_length(state, &y, 'y');
    float _w = resolve_length(state, &w, 'x');
    float _h = resolve_length(state, &h, 'y');

    length_t rx = {0, length_type_unknown};
    length_t ry = {0, length_type_unknown};

    parse_length(element, ATTR_RX, &rx, false, false);
    parse_length(element, ATTR_RY, &ry, false, false);

    float _rx = resolve_length(state, &rx, 'x');
    float _ry = resolve_length(state, &ry, 'y');

    if(!is_length_valid(rx)) _rx = _ry;
    if(!is_length_valid(ry)) _ry = _rx;

    render_state_t new_state;
    render_state_begin(element, &new_state, state);

    new_state.extents.x = _x;
    new_state.extents.y = _y;
    new_state.extents.w = _w;
    new_state.extents.h = _h;

    plutovg_path_reset(context->document->path);
    plutovg_path_add_round_rect(context->document->path, _x, _y, _w, _h, _rx, _ry);
    draw_shape(element, context, &new_state);
    render_state_end(&new_state);
}

static void render_poly(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(is_display_none(element) || (state->mode == render_mode_painting && is_visibility_hidden(element)))
        return;
    render_state_t new_state;
    render_state_begin(element, &new_state, state);

    plutovg_path_reset(context->document->path);
    parse_points(element, ATTR_POINTS, context->document->path);
    plutovg_path_extents(context->document->path, &new_state.extents, false);
    draw_shape(element, context, &new_state);
    render_state_end(&new_state);
}

static void render_path(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(is_display_none(element) || (state->mode == render_mode_painting && is_visibility_hidden(element)))
        return;
    render_state_t new_state;
    render_state_begin(element, &new_state, state);

    plutovg_path_reset(context->document->path);
    parse_path(element, ATTR_D, context->document->path);
    plutovg_path_extents(context->document->path, &new_state.extents, false);
    draw_shape(element, context, &new_state);
    render_state_end(&new_state);
}

static void transform_view_rect(const view_position_t* position, plutovg_rect_t* dst_rect, plutovg_rect_t* src_rect)
{
    if(position->align == view_align_none)
        return;
    float view_width = dst_rect->w;
    float view_height = dst_rect->h;
    float image_width = src_rect->w;
    float image_height = src_rect->h;
    if(position->scale == view_scale_meet) {
        float scale = image_height / image_width;
        if(view_height > view_width * scale) {
            dst_rect->h = view_width * scale;
            switch(position->align) {
            case view_align_x_min_y_mid:
            case view_align_x_mid_y_mid:
            case view_align_x_max_y_mid:
                dst_rect->y += (view_height - dst_rect->h) * 0.5f;
                break;
            case view_align_x_min_y_max:
            case view_align_x_mid_y_max:
            case view_align_x_max_y_max:
                dst_rect->y += view_height - dst_rect->h;
                break;
            default:
                break;
            }
        }

        if(view_width > view_height / scale) {
            dst_rect->w = view_height / scale;
            switch(position->align) {
            case view_align_x_mid_y_min:
            case view_align_x_mid_y_mid:
            case view_align_x_mid_y_max:
                dst_rect->x += (view_width - dst_rect->w) * 0.5f;
                break;
            case view_align_x_max_y_min:
            case view_align_x_max_y_mid:
            case view_align_x_max_y_max:
                dst_rect->x += view_width - dst_rect->w;
                break;
            default:
                break;
            }
        }
    } else if(position->scale == view_scale_slice) {
        float scale = image_height / image_width;
        if(view_height < view_width * scale) {
            src_rect->h = view_height * (image_width / view_width);
            switch(position->align) {
            case view_align_x_min_y_mid:
            case view_align_x_mid_y_mid:
            case view_align_x_max_y_mid:
                src_rect->y += (image_height - src_rect->h) * 0.5f;
                break;
            case view_align_x_min_y_max:
            case view_align_x_mid_y_max:
            case view_align_x_max_y_max:
                src_rect->y += image_height - src_rect->h;
                break;
            default:
                break;
            }
        }

        if(view_width < view_height / scale) {
            src_rect->w = view_width * (image_height / view_height);
            switch(position->align) {
            case view_align_x_mid_y_min:
            case view_align_x_mid_y_mid:
            case view_align_x_mid_y_max:
                src_rect->x += (image_width - src_rect->w) * 0.5f;
                break;
            case view_align_x_max_y_min:
            case view_align_x_max_y_mid:
            case view_align_x_max_y_max:
                src_rect->x += image_width - src_rect->w;
                break;
            default:
                break;
            }
        }
    }
}

__thread plutosvg_image_hook_t plutosvg_image_hook;
static plutovg_surface_t* load_image(const element_t* element)
{
    const string_t* value = find_attribute(element, ATTR_HREF, false);
    if(value == NULL)
        return NULL;
    const char* it = value->data;
    const char* end = it + value->length;
    if(plutosvg_image_hook && !(value->length > 5 && !strncmp(it, "data:", 5))) {
        /* (cyberbrowser: the host's image, by its id: what the recorder draws it as, no pixels here) */
        int w = 0, h = 0;
        int id = plutosvg_image_hook(it, (int)value->length, &w, &h);
        if(id < 0 || w <= 0 || h <= 0)
            return NULL;
        plutovg_surface_t* sf = plutovg_surface_create_for_data(NULL, w, h, w * 4);
        if(sf)
            plutovg_surface_set_image(sf, id);
        return sf;
    }
    if(!skip_string(&it, end, "data:image/png")
        && !skip_string(&it, end, "data:image/jpg")
        && !skip_string(&it, end, "data:image/jpeg")) {
        return NULL;
    }

    if(skip_string(&it, end, ";base64,"))
        return plutovg_surface_load_from_image_base64(it, end - it);
    return NULL;
}

static void draw_image(const element_t* element, render_context_t* context, render_state_t* state, float x, float y, float width, float height)
{
    if(state->mode == render_mode_bounding)
        return;
    plutovg_surface_t* image = load_image(element);
    if(image == NULL)
        return;
    float image_width = plutovg_surface_get_width(image);
    float image_height = plutovg_surface_get_height(image);

    plutovg_rect_t dst_rect = {x, y, width, height};
    plutovg_rect_t src_rect = {0, 0, image_width, image_height};
    view_position_t position = {view_align_x_mid_y_mid, view_scale_meet};

    parse_view_position(element, ATTR_PRESERVE_ASPECT_RATIO, &position);
    transform_view_rect(&position, &dst_rect, &src_rect);

    float scale_x = dst_rect.w / src_rect.w;
    float scale_y = dst_rect.h / src_rect.h;
    plutovg_matrix_t matrix = {scale_x, 0, 0, scale_y, -src_rect.x * scale_x, -src_rect.y * scale_y};

    plutovg_canvas_set_fill_rule(context->canvas, PLUTOVG_FILL_RULE_NON_ZERO);
    plutovg_canvas_set_opacity(context->canvas, state->opacity);
    plutovg_canvas_set_matrix(context->canvas, &state->matrix);
    plutovg_canvas_translate(context->canvas, dst_rect.x, dst_rect.y);
    plutovg_canvas_set_texture(context->canvas, image, PLUTOVG_TEXTURE_TYPE_PLAIN, 1, &matrix);
    plutovg_canvas_fill_rect(context->canvas, 0, 0, dst_rect.w, dst_rect.h);
    plutovg_surface_destroy(image);
}

static void render_image(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(is_display_none(element) || (state->mode == render_mode_painting && is_visibility_hidden(element)))
        return;
    length_t w = {0, length_type_fixed};
    length_t h = {0, length_type_fixed};

    parse_length(element, ATTR_WIDTH, &w, false, false);
    parse_length(element, ATTR_HEIGHT, &h, false, false);
    if(is_length_zero(w) || is_length_zero(h))
        return;
    length_t x = {0, length_type_fixed};
    length_t y = {0, length_type_fixed};

    parse_length(element, ATTR_X, &x, true, false);
    parse_length(element, ATTR_Y, &y, true, false);

    float _x = resolve_length(state, &x, 'x');
    float _y = resolve_length(state, &y, 'y');
    float _w = resolve_length(state, &w, 'x');
    float _h = resolve_length(state, &h, 'y');

    render_state_t new_state;
    render_state_begin(element, &new_state, state);

    new_state.extents.x = _x;
    new_state.extents.y = _y;
    new_state.extents.w = _w;
    new_state.extents.h = _h;
    draw_image(element, context, &new_state, _x, _y, _w, _h);
    render_state_end(&new_state);
}

/* (cyberbrowser: a length of a basic shape: px or a percentage of ref) */
static const char* clip_shape_len(const char* p, const char* end, float ref, float* out)
{
    while(p < end && (*p == ' ' || *p == '\t')) p++;
    /* (calc(): terms of % and px, added and taken away) */
    if(end - p > 5 && !strncmp(p, "calc(", 5)) {
        const char* q = p + 5;
        float acc = 0.f, sign = 1.f;
        int terms = 0;
        while(q < end) {
            while(q < end && *q == ' ') q++;
            if(q < end && *q == ')') { q++; break; }
            if(q < end && (*q == '+' || *q == '-') && (q + 1 < end && q[1] == ' ')) { sign = *q == '-' ? -1.f : 1.f; q++; continue; }
            float v;
            const char* q2 = clip_shape_len(q, end, ref, &v);
            if(!q2) return NULL;
            acc += sign * v;
            sign = 1.f;
            terms++;
            q = q2;
        }
        if(!terms) return NULL;
        *out = acc;
        return q;
    }
    char* e = NULL;
    char buf[32];
    size_t n = 0;
    while(p + n < end && n < sizeof(buf) - 1 && (isdigit((unsigned char)p[n]) || p[n] == '.' || p[n] == '-' || p[n] == '+')) { buf[n] = p[n]; n++; }
    if(!n) return NULL;
    buf[n] = 0;
    float v = strtof(buf, &e);
    p += n;
    if(p < end && *p == '%') { v = v * ref / 100.f; p++; }
    else if(p + 1 < end && p[0] == 'p' && p[1] == 'x') p += 2;
    *out = v;
    return p;
}

static bool element_box(const element_t* element, const render_state_t* parent, bool fill, plutovg_rect_t* out);
/* (cyberbrowser: clip-path inset() or circle() with an optional box keyword:
 * in the element's user space, its transform included, of its fill box, or
 * the viewport's box for view-box) */
static bool apply_clip_shape(const element_t* element, render_context_t* context, render_state_t* state, const char* it, const char* end)
{
    while(it < end && *it == ' ') it++;
    bool inset = end - it > 6 && !strncmp(it, "inset(", 6), circle = end - it > 7 && !strncmp(it, "circle(", 7);
    bool pathf = end - it > 5 && !strncmp(it, "path(", 5);
    if(!inset && !circle && !pathf)
        return false;
    const char* close = NULL;
    {
        int depth = 0;
        for(const char* q = it; q < end && !close; q++) {
            if(*q == '(') depth++;
            else if(*q == ')' && --depth == 0) close = q;
        }
    }
    if(!close)
        return false;
    bool view_box = false;
    for(const char* q = close + 1; q + 8 <= end; q++)
        if(!strncmp(q, "view-box", 8)) view_box = true;
    render_state_t ls;
    render_state_begin(element, &ls, state);
    plutovg_rect_t b = {0, 0, 0, 0};
    length_t lx = {0, length_type_fixed}, ly = {0, length_type_fixed}, lw = {0, length_type_fixed}, lh = {0, length_type_fixed};
    if(view_box) {
        b.w = state->view_width; b.h = state->view_height;
    } else if(element->id == TAG_RECT) {
        parse_length(element, ATTR_X, &lx, true, false);
        parse_length(element, ATTR_Y, &ly, true, false);
        parse_length(element, ATTR_WIDTH, &lw, false, false);
        parse_length(element, ATTR_HEIGHT, &lh, false, false);
        b.x = resolve_length(state, &lx, 'x'); b.y = resolve_length(state, &ly, 'y');
        b.w = resolve_length(state, &lw, 'x'); b.h = resolve_length(state, &lh, 'y');
    } else if(element->id == TAG_CIRCLE || element->id == TAG_ELLIPSE) {
        parse_length(element, ATTR_CX, &lx, true, false);
        parse_length(element, ATTR_CY, &ly, true, false);
        float rx, ry;
        if(element->id == TAG_CIRCLE) {
            parse_length(element, ATTR_R, &lw, false, false);
            rx = ry = resolve_length(state, &lw, 'o');
        } else {
            parse_length(element, ATTR_RX, &lw, false, false);
            parse_length(element, ATTR_RY, &lh, false, false);
            rx = resolve_length(state, &lw, 'x'); ry = resolve_length(state, &lh, 'y');
        }
        b.x = resolve_length(state, &lx, 'x') - rx; b.y = resolve_length(state, &ly, 'y') - ry; b.w = 2.f * rx; b.h = 2.f * ry;
    } else {
        /* (a container: its children's boxes in its user space, through their transforms; their strokes in for stroke-box) */
        bool sbox = false;
        for(const char* q = close + 1; q + 10 <= end; q++)
            if(!strncmp(q, "stroke-box", 10) || !strncmp(q, "border-box", 10)) sbox = true;
        plutovg_matrix_t inv;
        bool has_inv = plutovg_matrix_invert(&ls.matrix, &inv);
        bool any = false;
        for(const element_t* c = element->first_child; c; c = c->next_sibling) {
            plutovg_rect_t r;
            if(!element_box(c, &ls, !sbox, &r)) continue;
            if(has_inv) {
                render_state_t cs;
                render_state_begin(c, &cs, &ls);
                plutovg_matrix_t m;
                plutovg_matrix_multiply(&m, &cs.matrix, &inv);
                plutovg_matrix_map_rect(&m, &r, &r);
                render_state_end(&cs);
            }
            if(!any) { b = r; any = true; continue; }
            float x1 = b.x + b.w > r.x + r.w ? b.x + b.w : r.x + r.w, y1 = b.y + b.h > r.y + r.h ? b.y + b.h : r.y + r.h;
            if(r.x < b.x) b.x = r.x;
            if(r.y < b.y) b.y = r.y;
            b.w = x1 - b.x; b.h = y1 - b.y;
        }
        if(!any)
            return false;
    }
    plutovg_path_t* path = plutovg_path_create();
    const char* p = it + (inset ? 6 : pathf ? 5 : 7);
    if(pathf) {
        /* (path([fill-rule,] "data"): from the reference box's corner) */
        const char* q0 = p;
        while(q0 < close && *q0 != '"' && *q0 != '\'') q0++;
        if(q0 >= close) { plutovg_path_destroy(path); return false; }
        char quote = *q0++;
        const char* q1 = q0;
        while(q1 < close && *q1 != quote) q1++;
        if(!plutovg_path_parse(path, q0, (int)(q1 - q0))) { plutovg_path_destroy(path); return false; }
        plutovg_matrix_t tr;
        plutovg_matrix_init_translate(&tr, b.x, b.y);
        plutovg_path_transform(path, &tr);
    } else if(inset) {
        float v[4];
        int n = 0;
        while(n < 4) {
            const char* q = clip_shape_len(p, close, (n & 1) ? b.w : b.h, &v[n]);
            if(!q) break;
            p = q;
            n++;
        }
        if(n == 0) { plutovg_path_destroy(path); return false; }
        float t = v[0], r = n > 1 ? v[1] : t, bo = n > 2 ? v[2] : t, l = n > 3 ? v[3] : r;
        if(n > 1 && n < 4) { r = v[1]; l = v[1]; }
        if(n == 2) bo = v[0];
        float w = b.w - l - r, h = b.h - t - bo;
        if(w < 0.f) w = 0.f;
        if(h < 0.f) h = 0.f;
        plutovg_path_add_rect(path, b.x + l, b.y + t, w, h);
    } else {
        float rad;
        const char* q = clip_shape_len(p, close, sqrtf((b.w * b.w + b.h * b.h) / 2.f), &rad);
        if(!q) rad = (b.w < b.h ? b.w : b.h) / 2.f;   /* (closest-side, the shape centred) */
        float cx = b.x + b.w / 2.f, cy = b.y + b.h / 2.f;
        const char* at = q ? q : p;
        while(at < close && *at == ' ') at++;
        if(close - at > 3 && !strncmp(at, "at ", 3)) {
            float px, py;
            const char* q2 = clip_shape_len(at + 3, close, b.w, &px);
            if(q2 && clip_shape_len(q2, close, b.h, &py)) { cx = b.x + px; cy = b.y + py; }
        }
        plutovg_path_add_circle(path, cx, cy, rad);
    }
    plutovg_canvas_save(context->canvas);
    plutovg_canvas_set_matrix(context->canvas, &ls.matrix);
    plutovg_canvas_set_fill_rule(context->canvas, PLUTOVG_FILL_RULE_NON_ZERO);
    plutovg_canvas_clip_path(context->canvas, path);
    plutovg_path_destroy(path);
    return true;
}

/* (cyberbrowser: clip-path="url(#id)" of a <clipPath>: its circles, ellipses
 * and rects, in the user space the element is drawn in, the canvas clipped to
 * them; true when it was, and the canvas then saved) */
static bool apply_clip_path(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(state->mode != render_mode_painting)
        return false;
    const string_t* v = find_attribute(element, ATTR_CLIP_PATH, false);
    if(!v || !v->length)
        return false;
    const char* it = v->data;
    const char* end = it + v->length;
    if(apply_clip_shape(element, context, state, it, end))
        return true;
    string_t id;
    if(!parse_url_value(&it, end, &id))
        return false;
    const element_t* cp = find_element(context->document, &id);
    if(!cp || cp->id != TAG_CLIP_PATH)
        return false;
    plutovg_path_t* path = plutovg_path_create();
    for(const element_t* c = cp->first_child; c; c = c->next_sibling) {
        length_t cx = {0, length_type_fixed}, cy = {0, length_type_fixed}, rx = {0, length_type_fixed}, ry = {0, length_type_fixed};
        if(c->id == TAG_CIRCLE) {
            parse_length(c, ATTR_CX, &cx, true, false);
            parse_length(c, ATTR_CY, &cy, true, false);
            parse_length(c, ATTR_R, &rx, false, false);
            plutovg_path_add_circle(path, resolve_length(state, &cx, 'x'), resolve_length(state, &cy, 'y'), resolve_length(state, &rx, 'o'));
        } else if(c->id == TAG_ELLIPSE) {
            parse_length(c, ATTR_CX, &cx, true, false);
            parse_length(c, ATTR_CY, &cy, true, false);
            parse_length(c, ATTR_RX, &rx, false, false);
            parse_length(c, ATTR_RY, &ry, false, false);
            plutovg_path_add_ellipse(path, resolve_length(state, &cx, 'x'), resolve_length(state, &cy, 'y'),
                                     resolve_length(state, &rx, 'x'), resolve_length(state, &ry, 'y'));
        } else if(c->id == TAG_RECT) {
            parse_length(c, ATTR_X, &cx, true, false);
            parse_length(c, ATTR_Y, &cy, true, false);
            parse_length(c, ATTR_WIDTH, &rx, false, false);
            parse_length(c, ATTR_HEIGHT, &ry, false, false);
            plutovg_path_add_rect(path, resolve_length(state, &cx, 'x'), resolve_length(state, &cy, 'y'),
                                  resolve_length(state, &rx, 'x'), resolve_length(state, &ry, 'y'));
        } else if(c->id == TAG_PATH || c->id == TAG_POLYGON) {
            /* (its own transform onto its outline) */
            plutovg_path_t* tmp = plutovg_path_create();
            bool ok = c->id == TAG_PATH ? parse_path(c, ATTR_D, tmp) : parse_points(c, ATTR_POINTS, tmp);
            plutovg_matrix_t cm;
            plutovg_matrix_init_identity(&cm);
            bool has_tf = parse_transform(c, ATTR_TRANSFORM, &cm);
            if(ok)
                plutovg_path_add_path(path, tmp, has_tf ? &cm : NULL);
            plutovg_path_destroy(tmp);
        }
    }
    /* (objectBoundingBox: the element's fill box the unit square) */
    units_type_t cu = units_type_user_space_on_use;
    parse_units_type(cp, ATTR_CLIP_PATH_UNITS, &cu);
    if(cu == units_type_object_bounding_box) {
        plutovg_rect_t bb;
        if(!element_box(element, state, true, &bb) || IS_EMPTY_RECT(bb)) {
            plutovg_path_reset(path);
        } else {
            plutovg_matrix_t um;
            plutovg_matrix_init(&um, bb.w, 0, 0, bb.h, bb.x, bb.y);
            plutovg_path_transform(path, &um);
        }
    }
    /* (clip-rule, from its first shape) */
    plutovg_fill_rule_t rule = PLUTOVG_FILL_RULE_NON_ZERO;
    if(cp->first_child) {
        const string_t* cr = find_attribute(cp->first_child, ATTR_CLIP_RULE, true);
        if(cr && cr->length == 7 && !strncmp(cr->data, "evenodd", 7))
            rule = PLUTOVG_FILL_RULE_EVEN_ODD;
    }
    plutovg_canvas_save(context->canvas);
    plutovg_canvas_set_matrix(context->canvas, &state->matrix);
    plutovg_canvas_set_fill_rule(context->canvas, rule);
    plutovg_canvas_clip_path(context->canvas, path);
    plutovg_path_destroy(path);
    return true;
}

/* (cyberbrowser: an element with a filter or a CSS mask, while recording: it
 * recorded apart (plutosvg_rec_group), the GPU makes its image filtered and
 * masked, and that image drawn; nothing is drawn here) */
__thread int plutosvg_filter_margin;
__thread const plutosvg_rec_group_t* plutosvg_rec_group;
static __thread const element_t* t_filter_noclip;
static void render_element0(const element_t* element, render_context_t* context, render_state_t* state);
static void render_element_grp(const element_t* element, render_context_t* context, render_state_t* state);
__thread int plutosvg_rec_slot;
__thread float plutosvg_rec_slot_ctm[6];
static void render_element(const element_t* element, render_context_t* context, render_state_t* state)
{
    const string_t* sv = state->mode == render_mode_painting && plutovg_recorder ? find_attribute(element, ATTR_CB_SLOT, false) : NULL;
    if(!sv || !sv->length) {
        render_element_grp(element, context, state);
        return;
    }
    int keep = plutosvg_rec_slot;
    float kc[6];
    memcpy(kc, plutosvg_rec_slot_ctm, sizeof(kc));
    int k = 0;
    for(size_t i = 0; i < sv->length && i < 4 && sv->data[i] >= '0' && sv->data[i] <= '9'; i++)
        k = k * 10 + (sv->data[i] - '0');
    plutosvg_rec_slot = k;
    const plutovg_matrix_t* m = &state->matrix;
    plutosvg_rec_slot_ctm[0] = m->a; plutosvg_rec_slot_ctm[1] = m->b; plutosvg_rec_slot_ctm[2] = m->c;
    plutosvg_rec_slot_ctm[3] = m->d; plutosvg_rec_slot_ctm[4] = m->e; plutosvg_rec_slot_ctm[5] = m->f;
    render_element_grp(element, context, state);
    plutosvg_rec_slot = keep;
    memcpy(plutosvg_rec_slot_ctm, kc, sizeof(kc));
}
static void render_element_grp(const element_t* element, render_context_t* context, render_state_t* state)
{
    bool grp = state->mode == render_mode_painting && plutosvg_rec_group && plutovg_recorder && element->id != TAG_SVG;
    const string_t* fv = grp ? find_attribute(element, ATTR_FILTER, false) : NULL;
    if(fv && (!fv->length || (fv->length == 4 && !strncmp(fv->data, "none", 4)))) fv = NULL;
    const string_t* mv = grp ? find_attribute(element, ATTR_CB_MASK, false) : NULL;
    if(mv && !mv->length) mv = NULL;
    /* (cyberbrowser: an SVG mask="url(#m)" of the document itself (an SVG image's: an inline one's comes as
     * cb-mask): the <mask>'s content recorded apart, in the element's user space, and the GPU takes its
     * luminance as the element's alpha -- Google's icon sprites are 24-pixel squares masked to their glyphs) */
    const element_t* mel = NULL;
    if(grp && !mv) {
        const string_t* nv = find_attribute(element, ATTR_MASK, false);
        if(nv && nv->length) {
            const char* it = nv->data;
            string_t id;
            if(parse_url_value(&it, nv->data + nv->length, &id)) {
                mel = find_element(context->document, &id);
                if(mel && mel->id != TAG_MASK) mel = NULL;
            }
        }
    }
    if(!fv && !mv && !mel) {
        render_element0(element, context, state);
        return;
    }
    /* (no box, an empty element: nothing, filter or not) */
    {
        plutovg_rect_t eb = {0, 0, 0, 0};
        if(element->id != TAG_G && element->id != TAG_USE && element_box(element, state, true, &eb) && (eb.w <= 0.f || eb.h <= 0.f))
            return;
    }
    plutovg_surface_t* target = plutovg_canvas_get_surface(context->canvas);
    int w0 = plutovg_surface_get_width(target), h0 = plutovg_surface_get_height(target);
    /* (a filter: a margin round the surface, so what is drawn past its edges can blur or shadow in) */
    int M = fv && !mv && !mel ? plutosvg_filter_margin : 0;
    if((long long)(w0 + 2 * M) * (h0 + 2 * M) > 16LL * 1024 * 1024) M = 0;
    int w = w0 + 2 * M, h = h0 + 2 * M;
    const plutovg_recorder_t* keep_rec = plutovg_recorder;
    int mask_hd = -1;
    /* (a mask's layers, its content's and the element's, only the element's box on the surface, at OX OY: a sprite
     * sheet's 53 masked icons were three surface-sized images each, ~360 MB of a 4096-wide sheet, and the GPU dropped
     * them) */
    int OX = 0, OY = 0;
    if(mel) {
        plutovg_rect_t eb = {0, 0, 0, 0}, ed;
        /* (its object box is without its own transform: one with a transform keeps the whole surface) */
        const string_t* tv_ = find_attribute(element, ATTR_TRANSFORM, false);
        if(!(tv_ && tv_->length) && element_box(element, state, false, &eb)) {
            plutovg_matrix_map_rect(&state->matrix, &eb, &ed);
            int x0 = (int)floorf(ed.x) - 1, y0 = (int)floorf(ed.y) - 1, x1 = (int)ceilf(ed.x + ed.w) + 1, y1 = (int)ceilf(ed.y + ed.h) + 1;
            if(x0 < 0) x0 = 0;
            if(y0 < 0) y0 = 0;
            if(x1 > w0) x1 = w0;
            if(y1 > h0) y1 = h0;
            if(x1 <= x0 || y1 <= y0)
                return;   /* (all of it off the surface: nothing to draw) */
            OX = x0; OY = y0; w = x1 - x0; h = y1 - y0;
        }
    }
    plutovg_matrix_t keep_sm0 = state->matrix;
    if(OX || OY) { plutovg_matrix_t t; plutovg_matrix_init_translate(&t, (float)-OX, (float)-OY); plutovg_matrix_multiply(&state->matrix, &state->matrix, &t); }
    if(mel) {
        void* mt = plutosvg_rec_group->begin(w, h);
        plutovg_surface_t* msf = mt ? plutovg_surface_create(w, h) : NULL;
        plutovg_canvas_t* mc = msf ? plutovg_canvas_create(msf) : NULL;
        if(mc) {
            plutovg_matrix_t m0;
            plutovg_canvas_get_matrix(context->canvas, &m0);
            if(OX || OY) { plutovg_matrix_t t; plutovg_matrix_init_translate(&t, (float)-OX, (float)-OY); plutovg_matrix_multiply(&m0, &m0, &t); }
            plutovg_canvas_set_matrix(mc, &m0);
            plutovg_canvas_t* kc = context->canvas;
            context->canvas = mc;
            render_state_t es;
            render_state_begin(element, &es, state);
            render_children(mel, context, &es);
            render_state_end(&es);
            context->canvas = kc;
            plutovg_canvas_destroy(mc);
        }
        if(mt) mask_hd = plutosvg_rec_group->end(mt, NULL, NULL, 0, NULL, NULL, NULL, NULL, NULL, w, h);
        if(msf) plutovg_surface_destroy(msf);
        plutovg_recorder = keep_rec;
        if(mask_hd < 0) mel = NULL;
    }
    void* rec_tok = plutosvg_rec_group->begin(w, h);
    plutovg_surface_t* layer = rec_tok ? plutovg_surface_create(w, h) : NULL;
    plutovg_canvas_t* lc = layer ? plutovg_canvas_create(layer) : NULL;
    if(!lc) {
        if(layer) plutovg_surface_destroy(layer);
        if(rec_tok) plutosvg_rec_group->end(rec_tok, NULL, NULL, 0, NULL, NULL, NULL, NULL, NULL, 0, 0);
        plutovg_recorder = keep_rec;
        state->matrix = keep_sm0;
        render_element0(element, context, state);
        return;
    }
    plutovg_matrix_t m;
    plutovg_canvas_get_matrix(context->canvas, &m);
    if(OX || OY) { plutovg_matrix_t t; plutovg_matrix_init_translate(&t, (float)-OX, (float)-OY); plutovg_matrix_multiply(&m, &m, &t); }
    plutovg_matrix_t keep_sm = state->matrix;
    if(M) { plutovg_matrix_t t; plutovg_matrix_init_translate(&t, (float)M, (float)M); plutovg_matrix_multiply(&m, &m, &t); plutovg_matrix_multiply(&state->matrix, &state->matrix, &t); }
    plutovg_canvas_set_matrix(lc, &m);
    plutovg_canvas_t* keep = context->canvas;
    context->canvas = lc;
    t_filter_noclip = element;
    render_element0(element, context, state);
    t_filter_noclip = NULL;
    state->matrix = keep_sm;
    context->canvas = keep;
    plutovg_canvas_destroy(lc);
    /* the reference box: its fill box, where it is on the surface */
    plutovg_rect_t bb = {0, 0, 0, 0}, dev;
    float box[4] = {0, 0, 0, 0};
    if(element_box(element, state, true, &bb)) {
        /* (cyberbrowser: by the state's matrix, the viewBox's scale in it; the canvas's may not be set yet) */
        plutovg_matrix_map_rect(&state->matrix, &bb, &dev);
        box[0] = dev.x + M; box[1] = dev.y + M; box[2] = dev.w; box[3] = dev.h;
    }
    char* text = fv ? (char*)malloc(fv->length + 1) : NULL;
    if(text) { memcpy(text, fv->data, fv->length); text[fv->length] = 0; }
    char* mtext = mv ? (char*)malloc(mv->length + 1) : NULL;
    /* (a CSS mask: its boxes on the surface, the stroke's and the viewport's too, and its user space's scale and offset) */
    float fbx[4] = {box[0], box[1], box[2], box[3]}, sbx[4] = {box[0], box[1], box[2], box[3]}, vbx[4] = {0, 0, 0, 0};
    float sp[4] = {1.f, 1.f, 0.f, 0.f};
    if(mtext) {
        memcpy(mtext, mv->data, mv->length);
        mtext[mv->length] = 0;
        plutovg_rect_t sb = {0, 0, 0, 0}, sdev, vb = {0, 0, state->view_width, state->view_height}, vdev;
        if(element_box(element, state, false, &sb)) {
            plutovg_matrix_map_rect(&state->matrix, &sb, &sdev);
            sbx[0] = sdev.x; sbx[1] = sdev.y; sbx[2] = sdev.w; sbx[3] = sdev.h;
        }
        plutovg_matrix_map_rect(&state->matrix, &vb, &vdev);
        vbx[0] = vdev.x; vbx[1] = vdev.y; vbx[2] = vdev.w; vbx[3] = vdev.h;
        const plutovg_matrix_t* SM = &state->matrix;
        if(fabsf(SM->b) < 1e-6f && fabsf(SM->c) < 1e-6f && SM->a > 1e-6f && SM->d > 1e-6f) { sp[0] = SM->a; sp[1] = SM->d; sp[2] = SM->e; sp[3] = SM->f; }
    }
    if(mel && !mtext) {
        mtext = (char*)malloc(32);
        if(mtext) snprintf(mtext, 32, "svgmask:%d", mask_hd);
    }
    int hd = plutosvg_rec_group->end(rec_tok, text, box, M, mtext, fbx, sbx, vbx, sp, w, h);
    free(text);
    free(mtext);
    plutovg_recorder = keep_rec;
    state->matrix = keep_sm0;
    plutovg_surface_set_image(layer, hd);
    /* (the clip after the filter) */
    bool fclip = apply_clip_path(element, context, state);
    plutovg_canvas_save(keep);
    plutovg_canvas_reset_matrix(keep);
    { plutovg_matrix_t tm; plutovg_matrix_init_translate(&tm, (float)(OX - M), (float)(OY - M));
      plutovg_canvas_set_texture(keep, layer, PLUTOVG_TEXTURE_TYPE_PLAIN, 1.0f, &tm); }
    if(OX || OY || mel) plutovg_canvas_fill_rect(keep, (float)OX, (float)OY, (float)w, (float)h);
    else plutovg_canvas_fill_rect(keep, 0.0f, 0.0f, (float)w0, (float)h0);
    plutovg_canvas_restore(keep);
    if(fclip)
        plutovg_canvas_restore(keep);
    plutovg_surface_destroy(layer);
}

static void render_element0(const element_t* element, render_context_t* context, render_state_t* state)
{
    bool clipped = element != t_filter_noclip && apply_clip_path(element, context, state);
    switch(element->id) {
    case TAG_SVG:
        render_svg(element, context, state);
        break;
    case TAG_USE:
        render_use(element, context, state);
        break;
    case TAG_G:
        render_g(element, context, state);
        break;
    case TAG_LINE:
        render_line(element, context, state);
        break;
    case TAG_ELLIPSE:
        render_ellipse(element, context, state);
        break;
    case TAG_CIRCLE:
        render_circle(element, context, state);
        break;
    case TAG_RECT:
        render_rect(element, context, state);
        break;
    case TAG_POLYLINE:
    case TAG_POLYGON:
        render_poly(element, context, state);
        break;
    case TAG_PATH:
        render_path(element, context, state);
        break;
    case TAG_IMAGE:
        render_image(element, context, state);
        break;
    }
    if(clipped)
        plutovg_canvas_restore(context->canvas);
}

#define MAX_RENDER_DEPTH 256

static void render_children(const element_t* element, render_context_t* context, render_state_t* state)
{
    if(context->depth < MAX_RENDER_DEPTH) {
        const element_t* child = element->first_child;
        while(child) {
            context->depth++;
            render_element(child, context, state);
            context->depth--;
            child = child->next_sibling;
        }
    }
}

static __thread render_context_t* t_render_ctx;   /* (cyberbrowser: the render going on, for element_box) */

static bool element_box(const element_t* element, const render_state_t* parent, bool fill, plutovg_rect_t* out)
{
    if(t_render_ctx == NULL)
        return false;
    render_state_t tmp;
    tmp.parent = NULL;
    tmp.element = element->parent ? element->parent : element;
    tmp.mode = render_mode_bounding;
    tmp.opacity = 1.f;
    tmp.extents = INVALID_RECT;
    tmp.view_width = parent->view_width;
    tmp.view_height = parent->view_height;
    plutovg_matrix_init_identity(&tmp.matrix);
    const element_t* held_of = t_bbox_of;
    bool held_fill = t_bbox_fill;
    t_bbox_of = element;
    t_bbox_fill = fill;
    render_element(element, t_render_ctx, &tmp);
    t_bbox_of = held_of;
    t_bbox_fill = held_fill;
    if(IS_INVALID_RECT(tmp.extents))
        return false;
    *out = tmp.extents;
    return true;
}

bool plutosvg_document_render(const plutosvg_document_t* document, const char* id, plutovg_canvas_t* canvas, const plutovg_color_t* current_color, plutosvg_palette_func_t palette_func, void* closure)
{
    render_state_t state;
    state.parent = NULL;
    state.mode = render_mode_painting;
    state.opacity = 1.f;
    state.extents = INVALID_RECT;
    state.view_width = document->width;
    state.view_height = document->height;
    plutovg_canvas_get_matrix(canvas, &state.matrix);
    if(id == NULL) {
        state.element = document->root_element;
    } else {
        const string_t name = {id, strlen(id)};
        const element_t* element = find_element(document, &name);
        if(element == NULL)
            return false;
        state.element = element;
    }

    render_context_t context = {document, canvas, current_color, palette_func, closure, 0};
    render_context_t* held = t_render_ctx;
    t_render_ctx = &context;
    render_element(state.element, &context, &state);
    t_render_ctx = held;
    return true;
}

plutovg_surface_t* plutosvg_document_render_to_surface(const plutosvg_document_t* document, const char* id, int width, int height, const plutovg_color_t* current_color, plutosvg_palette_func_t palette_func, void* closure)
{
    plutovg_rect_t extents = {0, 0, document->width, document->height};
    if(id && !plutosvg_document_extents(document, id, &extents))
        return NULL;
    if(extents.w <= 0.f || extents.h <= 0.f)
        return NULL;
    if(width <= 0 && height <= 0) {
        width = (int)(ceilf(extents.w));
        height = (int)(ceilf(extents.h));
    } else if(width > 0 && height <= 0) {
        height = (int)(ceilf(width * extents.h / extents.w));
    } else if(height > 0 && width <= 0) {
        width = (int)(ceilf(height * extents.w / extents.h));
    }

    plutovg_surface_t* surface = plutovg_surface_create(width, height);
    if(surface == NULL)
        return NULL;
    plutovg_canvas_t* canvas = plutovg_canvas_create(surface);
    plutovg_canvas_scale(canvas, width / extents.w, height / extents.h);
    plutovg_canvas_translate(canvas, -extents.x, -extents.y);
    if(!plutosvg_document_render(document, id, canvas, current_color, palette_func, closure)) {
        plutovg_canvas_destroy(canvas);
        plutovg_surface_destroy(surface);
        return NULL;
    }

    plutovg_canvas_destroy(canvas);
    return surface;
}

float plutosvg_document_get_width(const plutosvg_document_t* document)
{
    return document->width;
}

float plutosvg_document_get_height(const plutosvg_document_t* document)
{
    return document->height;
}

bool plutosvg_document_extents(const plutosvg_document_t* document, const char* id, plutovg_rect_t* extents)
{
    render_state_t state;
    state.parent = NULL;
    state.mode = render_mode_bounding;
    state.opacity = 1.f;
    state.extents = INVALID_RECT;
    state.view_width = document->width;
    state.view_height = document->height;
    plutovg_matrix_init_identity(&state.matrix);
    if(id == NULL) {
        state.element = document->root_element;
    } else {
        const string_t name = {id, strlen(id)};
        const element_t* element = find_element(document, &name);
        if(element == NULL) {
            *extents = EMPTY_RECT;
            return false;
        }

        state.element = element;
    }

    render_context_t context = {document, NULL, NULL, NULL, NULL, 0};
    render_element(state.element, &context, &state);
    if(IS_INVALID_RECT(state.extents)) {
        *extents = EMPTY_RECT;
    } else {
        *extents = state.extents;
    }

    return true;
}

#ifdef PLUTOSVG_HAS_FREETYPE

#include "plutosvg-ft.h"

const void* plutosvg_ft_svg_hooks(void)
{
    return &plutosvg_ft_hooks;
}

#else

const void* plutosvg_ft_svg_hooks(void)
{
    return NULL;
}

#endif // PLUTOSVG_HAS_FREETYPE
