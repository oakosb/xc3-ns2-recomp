// mingw shim: the NVIDIA Streamline header includes <Softpub.h> with the Windows casing, while
// mingw-w64 only ships the lower-case <softpub.h>. The file system is case sensitive on Linux.
// (Only on the mingw include path: gfx.cmake adds cmake/mingw-shim for MINGW.)
#pragma once
#include <softpub.h>
