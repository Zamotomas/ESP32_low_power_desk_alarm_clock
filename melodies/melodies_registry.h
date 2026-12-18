#pragma once
#include <stddef.h>
#include "melody_01.h"
#include "melody_02.h"
#include "melody_03.h"
#include "melody_04.h"
#include "melody_05.h"
#include "melody_06.h"
#include "melody_07.h"

struct RtttlMelodyEntry {
  const char* name;
  const char* rtttl;
};

static const RtttlMelodyEntry MELODY_REGISTRY[] = {
  { "OldPhone", RTTTL_01 },
};

static const size_t MELODY_COUNT =
    sizeof(MELODY_REGISTRY) / sizeof(MELODY_REGISTRY[0]);