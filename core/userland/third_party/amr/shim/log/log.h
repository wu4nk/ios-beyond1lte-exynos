/* hakios: Android's log, for the two places the AMR codecs use it: nothing */
#ifndef HAKIOS_AMR_LOG_H
#define HAKIOS_AMR_LOG_H
#define ALOGE(...) ((void)0)
#define android_errorWriteLog(tag, msg) ((void)0)
#endif
