# SPDX-FileCopyrightText: 2026 CrossCrease
# SPDX-License-Identifier: GPL-2.0-or-later
#
# The game's build provides Dear ImGui (1.92+), SDL3 and nlohmann/json. Pass their targets:
#   set(CROSSCREASE_FRIENDS_PANEL_LIBS imgui SDL3::SDL3 nlohmann_json::nlohmann_json)
#   add_subdirectory(externals/friends-panel)
#   target_link_libraries(game PRIVATE crosscrease_friends_panel)
cmake_minimum_required(VERSION 3.16)
project(crosscrease_friends_panel LANGUAGES CXX)

add_library(crosscrease_friends_panel STATIC
    src/friends_panel.cpp
    src/id_account.cpp
    src/id_account.h
    include/crosscrease/friends_panel.h)
target_include_directories(crosscrease_friends_panel PUBLIC include)
target_compile_features(crosscrease_friends_panel PUBLIC cxx_std_20)
target_link_libraries(crosscrease_friends_panel PUBLIC ${CROSSCREASE_FRIENDS_PANEL_LIBS})
