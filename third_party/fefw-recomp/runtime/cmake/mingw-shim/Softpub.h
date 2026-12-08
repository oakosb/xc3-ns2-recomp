// mingw shim: the NVIDIA Streamline header includes <Softpub.h> with the Windows casing, while mingw-w64 only
// ships the lower-case <softpub.h>. On Linux (where CI builds) the file system is case sensitive, so the shim
// supplies the name that the real header does not have.
//
// #include_next, not #include: this file is also reachable as <softpub.h>, because on a case-insensitive file
// system (Windows, and the case-insensitive mounts some Linux setups use) <softpub.h> resolves to *this* file.
// A plain #include <softpub.h> therefore found itself, and every symbol from the real header - among them
// WINTRUST_ACTION_GENERIC_VERIFY_V2, which sl_security.h uses - silently disappeared. #include_next always means
// "the next header with this name on the search path", which is the mingw one in every casing situation.
#pragma once

#include_next <softpub.h>
