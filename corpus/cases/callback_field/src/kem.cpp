#include "kem.h"

#include <stdlib.h>

void *allocate(unsigned long size) { return malloc(size); }

int encaps(unsigned char *out) { return out[0]; }
int encaps_derand(unsigned char *out, const unsigned char *) { return out[0]; }

void set_common(Kem *kem) { kem->encaps = encaps; }

int kem_encaps_derand(const Kem *kem, unsigned char *out,
                      const unsigned char *seed) {
  if (!kem || !kem->encaps_derand)
    return -1;
  return kem->encaps(out) + kem->encaps_derand(out, seed);
}
