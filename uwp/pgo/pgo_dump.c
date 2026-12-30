// Training builds only (uwp/pgo/train.sh): writes the profile counters to a file when the app asks for it.
#include "InstrProfiling.h"
#include "InstrProfilingInternal.h"
#include <stdio.h>
#include <string.h>

int __llvm_profile_runtime; // instrumented objects ask for it
extern void (*uwp_pgo_dump_fn)(const char* path); // uwp_main.cpp

static uint32_t write_file(ProfDataWriter* w, ProfDataIOVec* v, uint32_t n)
{
	FILE* f = (FILE*)w->WriterCtx;
	for (uint32_t i = 0; i < n; i++)
	{
		const size_t bytes = v[i].ElmSize * v[i].NumElm;
		if (v[i].Data)
		{
			if (bytes && fwrite(v[i].Data, 1, bytes, f) != bytes)
				return 1;
		}
		else if (v[i].UseZeroPadding)
		{
			for (size_t k = 0; k < bytes; k++)
				fputc(0, f);
		}
		else
			fseek(f, (long)bytes, SEEK_CUR);
	}
	return 0;
}

static void dump(const char* path)
{
	FILE* f = fopen(path, "wb");
	if (!f)
		return;
	ProfDataWriter w = {write_file, f};
	lprofWriteData(&w, lprofGetVPDataReader(), 0);
	fclose(f);
}

__attribute__((constructor)) static void setup(void)
{
	uwp_pgo_dump_fn = dump;
}

// From InstrProfilingUtil.c, which also wants file mapping functions an app package cannot have
uint32_t lprofBoolCmpXchg(void** ptr, void* old_value, void* new_value)
{
	return __sync_bool_compare_and_swap(ptr, old_value, new_value);
}

void* lprofPtrFetchAdd(void** mem, long by)
{
	return (void*)__sync_fetch_and_add((intptr_t*)mem, by);
}
