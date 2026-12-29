cmake_minimum_required(VERSION 3.16)

project(boulderdash VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Автоматическая обработка moc/uic/rcc
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

find_package(Qt5 5.15 COMPONENTS Core Quick Gui Qml Multimedia REQUIRED)

include(CTest)

qt5_add_resources(QML_RESOURCES qml.qrc)

# Точка входа приложения
add_executable(boulderdash
    main.cpp
    src/gamesettings.cpp
    src/gamesettings.h
    src/gameengine.cpp
    src/gameengine.h
    src/landscapegenerator.cpp
    src/landscapegenerator.h
    src/levelphysics.cpp
    src/levelphysics.h
    ${QML_RESOURCES}
)

# Линковка с Qt-модулями
target_link_libraries(boulderdash PRIVATE
    Qt5::Core
    Qt5::Quick
    Qt5::Gui
    Qt5::Qml
    Qt5::Multimedia
)

# Журнал физики пишется в корень репозитория, чтобы его было удобно
# смотреть рядом с исходниками при ручном тестировании.
target_compile_definitions(boulderdash PRIVATE
    BOULDERDASH_LOG_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)

if(BUILD_TESTING)
    find_package(Qt5 5.15 COMPONENTS Test REQUIRED)

    add_executable(test_gameengine
        tests/test_gameengine.cpp
        src/gameengine.cpp
        src/gameengine.h
        src/landscapegenerator.cpp
        src/landscapegenerator.h
        src/levelphysics.cpp
        src/levelphysics.h
        ${QML_RESOURCES}
    )

    target_link_libraries(test_gameengine PRIVATE
        Qt5::Core
        Qt5::Qml
        Qt5::Test
    )
    target_compile_definitions(test_gameengine PRIVATE
        BOULDERDASH_LOG_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )

    add_executable(test_gamesettings tests/test_gamesettings.cpp src/gamesettings.cpp src/gamesettings.h)
    target_link_libraries(test_gamesettings PRIVATE Qt5::Core Qt5::Test)
    add_test(NAME gamesettings COMMAND test_gamesettings)
    add_executable(test_crystal_rules
        tests/test_crystal_rules.cpp
        src/gameengine.cpp
        src/landscapegenerator.cpp
        src/levelphysics.cpp
        ${QML_RESOURCES}
    )
    target_link_libraries(test_crystal_rules PRIVATE Qt5::Core Qt5::Qml Qt5::Test)
    target_compile_definitions(test_crystal_rules PRIVATE
        BOULDERDASH_LOG_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    add_test(NAME crystal_rules COMMAND test_crystal_rules)
    add_test(NAME gameengine COMMAND test_gameengine)
    add_executable(test_tilelibrary
        tests/test_tilelibrary.cpp
        src/gamesettings.cpp
        src/gamesettings.h
        src/gameengine.cpp
        src/gameengine.h
        src/landscapegenerator.cpp
        src/landscapegenerator.h
        src/levelphysics.cpp
        src/levelphysics.h
        ${QML_RESOURCES}
    )
    target_link_libraries(test_tilelibrary PRIVATE
        Qt5::Core Qt5::Gui Qt5::Quick Qt5::Qml Qt5::Test
    )
    target_compile_definitions(test_tilelibrary PRIVATE
        BOULDERDASH_LOG_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    add_test(NAME tilelibrary COMMAND test_tilelibrary)
    add_executable(test_startup tests/test_startup.cpp)
    target_link_libraries(test_startup PRIVATE Qt5::Core Qt5::Test)
    add_dependencies(test_startup boulderdash)
    add_test(NAME startup COMMAND test_startup)
    set_tests_properties(tilelibrary PROPERTIES ENVIRONMENT
        "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software")
    set_tests_properties(startup PROPERTIES ENVIRONMENT
        "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software")
endif()
