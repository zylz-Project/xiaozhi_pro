#pragma once
#include "voice_tts_provider.h"
namespace voice_tts {
inline constexpr char kAliModel[] = "qwen-audio-3.1-tts-flash";
inline constexpr char kAliInstruction[] =
    "按照文本原有语言，以自然亲切的交谈语气表达，随语意和标点自然变化"
    "语速、停顿和情绪，避免播报腔。";

class AliProvider final : public Provider {
public:
    Result Synthesize(const Request& request, Response& response) override;
};
}  // namespace voice_tts
