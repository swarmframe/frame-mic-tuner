// SPDX-License-Identifier: MIT
#pragma once

// LADSPA 1.1 ABI used by the bundled filters.
typedef float LADSPA_Data;
typedef int LADSPA_Properties;
typedef int LADSPA_PortDescriptor;
typedef int LADSPA_PortRangeHintDescriptor;

struct LADSPA_PortRangeHint {
    LADSPA_PortRangeHintDescriptor HintDescriptor;
    LADSPA_Data LowerBound;
    LADSPA_Data UpperBound;
};

typedef void* LADSPA_Handle;

struct LADSPA_Descriptor {
    unsigned long UniqueID;
    const char* Label;
    LADSPA_Properties Properties;
    const char* Name;
    const char* Maker;
    const char* Copyright;
    unsigned long PortCount;
    const LADSPA_PortDescriptor* PortDescriptors;
    const char* const* PortNames;
    const LADSPA_PortRangeHint* PortRangeHints;
    void* ImplementationData;
    LADSPA_Handle (*instantiate)(const LADSPA_Descriptor* descriptor, unsigned long sampleRate);
    void (*connect_port)(LADSPA_Handle instance, unsigned long port, LADSPA_Data* location);
    void (*activate)(LADSPA_Handle instance);
    void (*run)(LADSPA_Handle instance, unsigned long sampleCount);
    void (*run_adding)(LADSPA_Handle instance, unsigned long sampleCount);
    void (*set_run_adding_gain)(LADSPA_Handle instance, LADSPA_Data gain);
    void (*deactivate)(LADSPA_Handle instance);
    void (*cleanup)(LADSPA_Handle instance);
};

constexpr LADSPA_Properties kHardRtCapable = 0x4;
constexpr LADSPA_PortDescriptor kPortInput = 0x1;
constexpr LADSPA_PortDescriptor kPortOutput = 0x2;
constexpr LADSPA_PortDescriptor kPortControl = 0x4;
constexpr LADSPA_PortDescriptor kPortAudio = 0x8;
constexpr LADSPA_PortRangeHintDescriptor kHintBounded = 0x3;
constexpr LADSPA_PortRangeHintDescriptor kHintDefaultMiddle = 0xC0;
