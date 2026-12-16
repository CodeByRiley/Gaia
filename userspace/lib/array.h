#ifndef GAIA_ARRAY_H
#define GAIA_ARRAY_H

#include <stddef.h>

struct array {
  void *data;
  size_t count;
  size_t capacity;
  size_t element_size;
};

void array_init(struct array *arr, size_t element_size);
void array_destroy(struct array *arr);

int array_reserve(struct array *arr, size_t capacity);
int array_push(struct array *arr, const void *element);
int array_pop(struct array *arr, void *out);
int array_remove(struct array *arr, size_t index);

void *array_get(struct array *arr, size_t index);
void array_clear(struct array *arr);

#define ARRAY_AT(type, arr, index) \
  ((type *)array_get((arr), (index)))

#endif /* GAIA_ARRAY_H */
