// TapePhaseClap.h
// The three entry functions clap-wrapper links into every format.

#pragma once

bool tbtapephase_entry_init (const char* pluginPath);
void tbtapephase_entry_deinit();
const void* tbtapephase_entry_get_factory (const char* factoryId);
