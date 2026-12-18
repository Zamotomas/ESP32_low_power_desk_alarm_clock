#pragma once

struct ToneStep {
  uint16_t freq;
  uint16_t ms;
};

// Timbre estilo teléfono antiguo: ráfagas cortas y pausas secas
static const ToneStep MELODY_01[] = {
  {880, 110}, {0, 55}, {880, 110}, {0, 55},
  {880, 110}, {0, 420}
};