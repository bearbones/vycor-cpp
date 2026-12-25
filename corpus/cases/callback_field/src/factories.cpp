#include "kem.h"

#include <stdlib.h>

Kem *kem_first() {
  Kem *kem = static_cast<Kem *>(allocate(sizeof(Kem)));
  if (kem == nullptr)
    return nullptr;
  kem->name = "first";
  kem->encaps_derand = encaps_derand;
  set_common(kem);
  return kem;
}

Kem *kem_second() {
  Kem *kem = static_cast<Kem *>(allocate(sizeof(Kem)));
  if (kem == nullptr)
    return nullptr;
  kem->name = "second";
  set_common(kem);
  return kem;
}

Kem *kem_cleared() {
  Kem *kem = static_cast<Kem *>(calloc(1, sizeof(Kem)));
  if (kem != nullptr)
    kem->encaps = encaps;
  return kem;
}
