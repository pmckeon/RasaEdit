// DevEnv.h - developer switches (logs, profilers, test hooks, tuning knobs), shared by trrender and the programs built on it.
//
// Every developer switch is read through devEnv(name), never getenv: a build with OPENRASA_DEVTOOLS 0 (OpenRasa's public builds - the
// CMake option OPENRASA_DEVTOOLS, OFF by default) answers "not set" as a constant, so the code behind each switch is left out and no
// player's build runs it. With OPENRASA_DEVTOOLS 1 a switch is taken from the environment, else from the file OpenRasa.dev beside the
// executable or in the working directory: one NAME=VALUE per line (a bare NAME means 1), '#' starts a comment - for machines where
// setting environment variables is awkward (the XP VM). Programs that do not define the macro (RasaEdit) get the switches as before.
//
// Settings a player may need (the game folder, turning ray tracing off for a broken driver) are not developer switches: they keep
// std::getenv.
#pragma once

#ifndef OPENRASA_DEVTOOLS
#define OPENRASA_DEVTOOLS 1
#endif

constexpr bool kDevTools = OPENRASA_DEVTOOLS != 0;

#if OPENRASA_DEVTOOLS
const char* devEnv(const char* name);   // the switch's value, nullptr when it is not set
#else
constexpr const char* devEnv(const char*) { return nullptr; }   // constexpr: every "static const bool x = devEnv(...)" folds to false
#endif
