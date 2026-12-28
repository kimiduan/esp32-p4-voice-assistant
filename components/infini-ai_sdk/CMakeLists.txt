set(INFINI_AI_SDK_SRCS
    # --- New public-API implementation (infini_ai::) ---
    "src/types.cc"
    "src/config_validate.cc"
    "src/client.cc"
    "src/providers/infiniai/llm_infiniai.cc"
    "src/providers/infiniai/vision_infiniai.cc"
    "src/providers/aliyun/asr_paraformer.cc"
    "src/providers/aliyun/asr_paraformer_protocol.cc"
    "src/providers/aliyun/tts_cosyvoice.cc"
    "src/providers/aliyun/tts_cosyvoice_protocol.cc"
    "src/memory/summarizing_memory.cc"
    "src/session/voice_chat_session_impl.cc"
)

idf_component_register(
    SRCS ${INFINI_AI_SDK_SRCS}
    INCLUDE_DIRS "include" "src"
    REQUIRES
        78__esp-ml307   # Http client
        esp_hw_support
        esp_timer
        freertos
        json
        log
        mbedtls
)
