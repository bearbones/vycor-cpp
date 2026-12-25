#include "image.h"

#include <stdlib.h>

void destroy(Image *image) {
  delete[] image->pixels;
  free(image->name);
  if (image->own_palette)
    delete[] image->palette;
  else
    free(image->palette);
}

void release_text(char *text) { delete[] text; }
void release_text_wrong(char *text) { free(text); }

int main() {
  Image image{};
  load(&image, "a", 16);
  char *text = describe(&image);
  release_text(text);
  release_text_wrong(describe(&image));
  destroy(&image);
}
