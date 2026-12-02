#pragma once
#include <cstring>

struct KeyInfo {
  UINT repeatCount : 16;
  UINT scanCode : 8;
  UINT isExtended : 1;
  UINT reserved : 4;
  UINT contextCode : 1;
  UINT prevKeyState : 1;
  UINT isKeyUp : 1;

  KeyInfo(LPARAM lparam) {
    const UINT32 bits = static_cast<UINT32>(lparam);
    static_assert(sizeof(KeyInfo) == sizeof(bits));
    memcpy(this, &bits, sizeof(bits));
  }

  operator UINT32() { UINT32 v; memcpy(&v, this, sizeof(v)); return v; }
};
