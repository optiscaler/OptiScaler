#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>

// Thread names for the log: SetThreadDescription, or the debugger naming exception older engines raise (caught from
// Install on). Only a label, never part of a decision.
class ThreadNames
{
  public:
    static void Install();
    static void Uninstall();
    // "tid" or "tid (name)"
    static std::string Label(uint32_t tid);

  private:
    struct Entry
    {
        std::atomic<uint32_t> tid { 0 };
        char name[64] {};
    };

    inline static std::array<Entry, 256> _names {};
    inline static void* _handler = nullptr;

    static long __stdcall Handler(EXCEPTION_POINTERS* info);
    static std::string Name(uint32_t tid);
};
