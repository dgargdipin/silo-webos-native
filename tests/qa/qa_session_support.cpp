// PlayerSession now owns SubtitleService. The opt-in QA target still omits
// these objects. Supply them here, as qa_reopen.cpp does for MediaIoWorker,
// until the target links them directly.
#include "player/subtitle_decoder.cpp"
#include "player/subtitle_compositor.cpp"
#include "player/subtitle_service.cpp"
