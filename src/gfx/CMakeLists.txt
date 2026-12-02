add_library(st_gfx STATIC
    Bitmap.h
    Canvas.h
    ComPtr.h
    Device.h
    IconGrid.h
    Icons.h
    ImageCache.cpp ImageCache.h
    ImageDecode.h
    Text.cpp Text.h
    TextShape.h
    Theme.cpp Theme.h
    ThemeSpec.cpp ThemeSpec.h
    Types.cpp Types.h
)
if(WIN32)
    # Direct2D / DirectWrite / WIC backends.
    target_sources(st_gfx PRIVATE
        Bitmap_win.cpp
        Canvas_d2d.cpp
        Device_win.cpp
        Icons_d2d.cpp
        ImageDecode_win.cpp
        Text_dwrite.cpp
        TextShape_d2d.cpp)
    # dcomp: DirectComposition, the swap chain of a window with a system backdrop (Mica, WindowTarget::useComposition).
    target_link_libraries(st_gfx PUBLIC st_core dcomp)
else()
    # cairo (drawing), Pango + HarfBuzz + fontconfig (text, the bundled fonts), librsvg (icons), libjpeg-turbo / libpng /
    # libwebp (artwork), GIO (the network monitor).
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ST_GFX_DEPS REQUIRED IMPORTED_TARGET
        cairo pangocairo pangoft2 fontconfig harfbuzz librsvg-2.0 libpng libjpeg libwebp gdk-pixbuf-2.0 gio-2.0)
    target_sources(st_gfx PRIVATE
        Bitmap_cairo.cpp
        Blur.cpp Blur.h
        Canvas_cairo.cpp
        Device_linux.cpp
        Icons_rsvg.cpp
        ImageDecode_linux.cpp
        Text_pango.cpp)
    target_link_libraries(st_gfx PUBLIC st_core PkgConfig::ST_GFX_DEPS)
endif()
