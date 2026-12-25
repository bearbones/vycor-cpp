#pragma once

// A table of functions filled in by one factory per algorithm.
struct Kem {
  const char *name;
  int (*encaps)(unsigned char *out);
  int (*encaps_derand)(unsigned char *out, const unsigned char *seed);
};

void *allocate(unsigned long size); // malloc
void set_common(Kem *kem);          // sets encaps

Kem *kem_first();
Kem *kem_second(); // never sets encaps_derand
Kem *kem_cleared();
int kem_encaps_derand(const Kem *kem, unsigned char *out,
                      const unsigned char *seed);
int encaps(unsigned char *out);
int encaps_derand(unsigned char *out, const unsigned char *seed);
