#pragma once
// Copy to secrets.h and fill in before flashing.
// The sketch picks one set with USE_PRODUCTION (top of the .ino).
#define PRODUCTION_MONITOR_URL     "https://cacao.parkerlabs.dev/api/monitor/readings"
#define PRODUCTION_MONITOR_API_KEY "REPLACEME"
#define DEV_MONITOR_URL            "https://REPLACEME/api/monitor/readings"
#define DEV_MONITOR_API_KEY        "REPLACEME"
#define HEALTH_URL                 "https://cacao.parkerlabs.dev/api/monitor/health"
