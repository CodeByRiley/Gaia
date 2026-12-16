#include <lib/array.h>

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ARRAY_INITIAL_CAPACITY 8

void array_init(struct array *arr, size_t element_size) {
  *arr = (struct array){.data = NULL, .count = 0, .capacity = 0, .element_size = element_size};
}

void array_destroy(struct array *arr) {
  free(arr->data);
  *arr = (struct array){0};
}

int array_reserve(struct array *arr, size_t capacity) {
  if (!arr->element_size) {
    errno = EINVAL;
    return -1;
  }

  if (capacity <= arr->capacity)
    return 0;

  if (capacity > SIZE_MAX / arr->element_size) {
    errno = EOVERFLOW;
    return -1;
  }

  void *data = realloc(arr->data, capacity * arr->element_size);

  if (!data)
    return -1;

  arr->data     = data;
  arr->capacity = capacity;

  return 0;
}

static int array_grow(struct array *arr) {
  if (arr->count < arr->capacity)
    return 0;

  if (arr->capacity > SIZE_MAX / 2) {
    errno = EOVERFLOW;
    return -1;
  }

  size_t capacity = arr->capacity ? arr->capacity * 2 : ARRAY_INITIAL_CAPACITY;

  return array_reserve(arr, capacity);
}

void *array_get(struct array *arr, size_t index) {
  if (index >= arr->count) {
    errno = ERANGE;
    return NULL;
  }

  return (char *)arr->data + index * arr->element_size;
}

int array_push(struct array *arr, const void *element) {
  if (!element || !arr->element_size) {
    errno = EINVAL;
    return -1;
  }

  if (array_grow(arr) != 0)
    return -1;

  void *dst = (char *)arr->data + arr->count * arr->element_size;

  memcpy(dst, element, arr->element_size);

  arr->count++;

  return 0;
}

int array_pop(struct array *arr, void *out) {
  if (!arr->count) {
    errno = ERANGE;
    return -1;
  }

  if (out)
    memcpy(out, array_get(arr, arr->count - 1), arr->element_size);

  arr->count--;

  return 0;
}

int array_remove(struct array *arr, size_t index) {
  if (index >= arr->count) {
    errno = ERANGE;
    return -1;
  }

  char *dst = (char *)arr->data + index * arr->element_size;

  size_t remaining = arr->count - index - 1;

  if (remaining)
    memmove(dst, dst + arr->element_size, remaining * arr->element_size);

  arr->count--;

  return 0;
}

void array_clear(struct array *arr) { arr->count = 0; }
