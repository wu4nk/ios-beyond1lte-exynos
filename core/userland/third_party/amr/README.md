# AMR and AMR-WB codecs

Android's speech codecs, copied unchanged from AOSP `frameworks/av/media/codecs/{amrnb,amrwb}` and
`frameworks/av/media/libstagefright/codecs/common` (LineageOS tree). They are Apache 2.0; each directory keeps its
`NOTICE`. Only the sources the AOSP `Android.bp` builds are here. `shim/log/log.h` stands in for Android's log.

`userland/src/voice_amr.cpp` uses them for a VoLTE call's voice: AMR (8 kHz) and AMR-WB (16 kHz), decoded and encoded
in the audio plug-in (`HakiosAudio.driver`).
