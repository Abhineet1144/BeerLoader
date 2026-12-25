/* Beer OpenGL (BGL): GL object names and share groups. */
#include "bgl_internal.h"

#include <stdlib.h>
#include <string.h>

BglShare *bgl_share_create(void)
{
    BglShare *share = calloc(1, sizeof(*share));
    if (share) pthread_mutex_init(&share->lock, NULL);
    return share;
}

static int names_reserve(BglNames *names, GLuint name)
{
    if (name < names->capacity) return 1;
    /* Names come from the application (glBindTexture of a name it chose): the doubling wrapped to 0 and never
     * ended for names from 0x80000000, and a name just below asked for gigabytes. */
    if (name >= (1u << 24)) return 0;
    uint32_t capacity = names->capacity ? names->capacity : 64;
    while (capacity <= name) capacity *= 2;
    void **grown = realloc(names->items, capacity * sizeof(*grown));
    if (!grown) return 0;
    memset(grown + names->capacity, 0, (capacity - names->capacity) * sizeof(*grown));
    names->items = grown;
    names->capacity = capacity;
    return 1;
}

/* Lowest free name above 0. */
GLuint bgl_name_alloc(BglNames *names, void *object)
{
    GLuint name = 1;
    while (name < names->capacity && names->items[name]) ++name;
    if (!names_reserve(names, name)) return 0;
    names->items[name] = object;
    return name;
}

void *bgl_name_get(BglNames *names, GLuint name)
{
    return name && name < names->capacity ? names->items[name] : NULL;
}

void bgl_name_set(BglNames *names, GLuint name, void *object)
{
    if (name && names_reserve(names, name)) names->items[name] = object;
}

void bgl_name_free(BglNames *names, GLuint name)
{
    if (name && name < names->capacity) names->items[name] = NULL;
}
