#pragma once
#include <stddef.h>
#include "melody_01.h"
#include "melody_02.h"
#include "melody_03.h"
#include "melody_04.h"
#include "melody_05.h"
#include "melody_06.h"
#include "melody_07.h"

struct MelodyEntry {
  const char* name;
  const ToneStep* steps;
  size_t count;
};

#define MELODY_ITEM(arr) { #arr, arr, sizeof(arr) / sizeof((arr)[0]) }

static const MelodyEntry MELODY_REGISTRY[] = {
  MELODY_ITEM(MELODY_01),
  MELODY_ITEM(MELODY_02),
  MELODY_ITEM(MELODY_03),
  MELODY_ITEM(MELODY_04),
  MELODY_ITEM(MELODY_05),
  MELODY_ITEM(MELODY_06),
  MELODY_ITEM(MELODY_07),
};

static const size_t MELODY_COUNT =
    sizeof(MELODY_REGISTRY) / sizeof(MELODY_REGISTRY[0]);