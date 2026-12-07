# EMBED_FILES links each clip into flash as _binary_clip_<ext>_start/_end
idf_component_register(
    SRCS "main.cpp"
    INCLUDE_DIRS "."
    REQUIRES micro-decoder esp_timer
    EMBED_FILES "clip.flac" "clip.mp3" "clip.opus" "clip.ogg" "clip.wav"
)
