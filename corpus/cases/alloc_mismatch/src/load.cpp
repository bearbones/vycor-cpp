#include "image.h"

#include <stdlib.h>
#include <string.h>

void load(Image *image, const char *name, unsigned size) {
  image->pixels = static_cast<unsigned char *>(malloc(size));
  image->name = strdup(name);
  if (image->own_palette)
    image->palette = new int[256];
  else
    image->palette = static_cast<int *>(calloc(256, sizeof(int)));
}

char *describe(const Image *image) {
  char *text = new char[strlen(image->name) + 1];
  strcpy(text, image->name);
  return text;
}
