#include "wzh_conversation_sounds.h"

#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
#include "conversation_wait_sound.h"
#endif

namespace wzh {

std::string_view ConversationExitSound() {
    extern const char start[] asm("_binary_conversation_exit_ogg_start");
    extern const char end[] asm("_binary_conversation_exit_ogg_end");
    return {start, static_cast<size_t>(end - start)};
}

#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
const ConversationWaitClips& ConversationWaitSounds() {
    extern const int8_t first[] asm("_binary_conversation_wait_1_pcm_start");
    extern const int8_t first_end[] asm("_binary_conversation_wait_1_pcm_end");
    extern const int8_t second[] asm("_binary_conversation_wait_2_pcm_start");
    extern const int8_t second_end[] asm("_binary_conversation_wait_2_pcm_end");
    extern const int8_t third[] asm("_binary_conversation_wait_3_pcm_start");
    extern const int8_t third_end[] asm("_binary_conversation_wait_3_pcm_end");
    static const ConversationWaitClips sounds{{{
        {first, static_cast<size_t>(first_end - first)},
        {second, static_cast<size_t>(second_end - second)},
        {third, static_cast<size_t>(third_end - third)},
    }}};
    return sounds;
}
#endif

}  // namespace wzh
