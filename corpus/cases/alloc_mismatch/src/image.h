#pragma once

struct Image {
  unsigned char *pixels; // malloc in load.cpp, delete[] in image.cpp
  char *name;            // strdup and free
  int *palette;          // new[] or malloc, chosen by a flag
  bool own_palette;
};

void load(Image *image, const char *name, unsigned size);
void destroy(Image *image);
char *describe(const Image *image);  // new[]
void release_text(char *text);       // delete[]
void release_text_wrong(char *text); // free
