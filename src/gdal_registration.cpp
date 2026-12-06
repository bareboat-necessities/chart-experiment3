#include "gdal_registration.hpp"

#include <gdal.h>

void chart::registerGdalDrivers() {
    static const bool registered = [] {
        GDALAllRegister();
        return true;
    }();
    (void)registered;
}

// The pinned source files call GDALAllRegister directly. Route those calls
// through the application's one-time initialization as well.
extern "C" void CPL_STDCALL chartRegisterGdalDrivers() {
    chart::registerGdalDrivers();
}
