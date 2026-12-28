// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Structs whose layout depends on the architecture, each in its own way, and
// one whose layout does not.
#ifndef FUSEWIRE_KERNEL_LAYOUTS_PLANTED_H_
#define FUSEWIRE_KERNEL_LAYOUTS_PLANTED_H_

#include <stdint.h>

// Four bytes on a 32-bit architecture.
struct planted_long {
  unsigned long value;
};

// A union hides it: neither the size nor an offset differs.
struct planted_long_in_union {
  union {
    uint64_t wide;
    unsigned long value;
  };
};

struct planted_pointer {
  char *value;
};

struct planted_pointer_in_union {
  union {
    uint64_t wide;
    struct planted_pointer *value;
  };
};

struct planted_length {
  uint8_t value[sizeof(long)];
};

struct planted_condition {
#ifdef __sparc__
  uint64_t value;
#else
  uint32_t value;
#endif
};

// i386 and m68k put `second` at byte 4, and the others at byte 8.
struct planted_hole {
  uint32_t first;
  uint64_t second;
};

// Its size is 12 on i386, and 16 on the others.
struct planted_tail {
  uint64_t first;
  uint32_t second;
};

struct planted_hole_in_union {
  union {
    uint64_t wide;
    struct {
      uint16_t first;
      uint32_t second;
    } narrow;
  };
};

struct planted_bits {
  uint32_t first : 4;
  uint32_t second : 28;
};

// The same everywhere.
struct planted_plain {
  uint64_t first;
  uint16_t second;
  uint8_t padding[6];
  union {
    struct {
      uint64_t address;
      uint32_t length;
      uint32_t reserved;
    } buffer;
    uint16_t index;
  };
  char name[];
};

#endif  // FUSEWIRE_KERNEL_LAYOUTS_PLANTED_H_
