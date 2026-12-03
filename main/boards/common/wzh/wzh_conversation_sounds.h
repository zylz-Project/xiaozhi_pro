#ifndef WZH_CONVERSATION_SOUNDS_H_
#define WZH_CONVERSATION_SOUNDS_H_

#include <sdkconfig.h>
#include <string_view>

struct ConversationWaitClips;

namespace wzh {

// Immutable, firmware-bundled descending cue; uses the normal AudioService path.
std::string_view ConversationExitSound();

#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
const ConversationWaitClips& ConversationWaitSounds();
#endif

}  // namespace wzh

#endif  // WZH_CONVERSATION_SOUNDS_H_
