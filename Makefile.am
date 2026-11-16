lib_LTLIBRARIES = libalsatoss4.la libaoss4.la
bin_SCRIPTS = aoss4
man_MANS = aoss4.1
EXTRA_DIST = aoss4.1

libaoss_la_SOURCES = alsa-oss4.c
libaoss_la_LIBADD = -ldl -lalsatoss4

libalsatoss_la_SOURCES = pcm.c mixer.c
libalsatoss_la_LIBADD = -lasound

clean:
	rm -f aoss4
