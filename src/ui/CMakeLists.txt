add_library(st_ui STATIC
    Acrylic.cpp Acrylic.h
    Anim.cpp Anim.h
    Controls.cpp Controls.h
    HoldGesture.cpp HoldGesture.h
    Layout.cpp Layout.h
    PageMotion.cpp PageMotion.h
    Micro.cpp Micro.h MicroPaint.cpp
    Popups.cpp Popups.h
    ScrollDemo.cpp
    ScrollPhysics.cpp ScrollPhysics.h
    TextBox.cpp TextBox.h
    TextEdit.cpp TextEdit.h
    Widget.cpp Widget.h
    Window.cpp Window.h
)
target_link_libraries(st_ui PUBLIC st_gfx)
