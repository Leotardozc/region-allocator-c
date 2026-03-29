/* test.c:  Spaces test runner.
 *
 * Copyright (c) 2021-2026 Praveen Vaddadi <thynktank@gmail.com>
 * Released under the MIT License.  See LICENSE for details.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <assert.h>
#include <limits.h>
#include <signal.h>
#include <pthread.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include "../spaces.h"
#ifdef MALLOCONLY
#undef malloc
#undef realloc
#undef free
#endif

#ifdef SILENT
void trace(FILE *, ...);
void trace(FILE *x, ...) { (void)x; }
#else
#define trace fprintf
#endif

#ifndef min
#define min(a,b) (((a) < (b)) ? (a) : (b))
#endif

typedef struct { size_t size; void *ptr; } Block;
typedef struct { size_t count; Block *blocks; } Arena;

static double  TICKS_PER_SEC;
FILE          *g_out, *g_in;
unsigned       g_nchunks     = 1;
unsigned       g_max_blk     = 1000;
unsigned       g_min_blk     = 1;
short          g_fixed_blk   = -1;
unsigned short g_fixed_sz    = 256;
size_t         g_ncalls      = 1000;
unsigned       g_max_sub     = 0;
unsigned long  g_free_thresh = 0;
long           g_steady_sec  = 0L;
int            g_per_thread  = 0;
unsigned       g_nthreads    = 1;
#ifdef ITERATE
unsigned       g_niters      = 1;
#endif


size_t heap_used(void)               { return (size_t)sbrk(0); }
int    num_cpus(void)                { return get_nprocs(); }
unsigned long thread_id(void)        { return (unsigned long)pthread_self(); }

pthread_t spawn_thread(void *(*fn)(void *), void *arg)
{
	pthread_t tid = 0;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	return (pthread_create(&tid, &attr, fn, arg) == -1) ? 0 : tid;
}

void join_threads(pthread_t tids[], unsigned n)
{
	while (n--) pthread_join(tids[n], NULL);
}


unsigned rand_size(void)
{
	return g_min_blk + (rand() * rand()) % (g_max_blk - g_min_blk + 1);
}

unsigned long to_kb(size_t bytes)
{
	return (unsigned long)((bytes + 512) / 1024L);
}

size_t prompt(char *msg, size_t def, char fmt_ch)
{
	char *arg = NULL, *err;
	size_t val;
	char buf[12];
	static char fmt[] = "\n%s [%lu]: ";
	fmt[7] = fmt_ch;
	trace(g_out, fmt, msg, def);
	if (fgets(buf, 11, g_in)) arg = buf;

	if (arg && ((val = strtoul(arg, &err, 10)) != 0
	            || (*err == '\n' && arg != err)))
	{
		trace(g_out, fmt_ch == 'i' ? "%ld" : "%lu",
		      fmt_ch == 'i' ? (long)val : (unsigned long)val);
		return val;
	}
	trace(g_out, fmt_ch == 'i' ? "%ld" : "%lu",
	      fmt_ch == 'i' ? (long)def : (unsigned long)def);
	return def;
}


void arena_reset(Arena *a)
{
	unsigned i;
	for (i = 0; i < g_nchunks; i++) a[i].count = 0;
}

void arena_push(Arena *a, void *ptr, unsigned sz)
{
	Block *b = &a->blocks[a->count++];
	b->ptr = ptr; b->size = sz;
}

void arena_remove(Arena *a, Block *b)
{
	assert(b < a->blocks + a->count);
	*b = a->blocks[--a->count];
}

Block *arena_pick(Arena *a)
{
	return a->count == 0
	    ? NULL : &a->blocks[(unsigned)(rand() + rand()) % a->count];
}


#ifndef MALLOCONLY
int chunks_init(Arena *arr, SpacesChunk *c, unsigned max_sub, int blk_sz)
{
	unsigned i;
	for (i = 0; i < g_nchunks; i++)
	{
		SpacesChunk ch;
		arr[i].count = 0;
		if ((ch = c[i] = spaces_chunk_create(
				g_per_thread ? 0 : SPACES_CHUNK_SERIALIZE)) == NULL)
		{
			unsigned j;
			for (j = 0; j < i; j++)
				if (c[j]) { spaces_chunk_destroy(c[j]); c[j] = NULL; }
			return 0;
		}
		if (max_sub) spaces_chunk_set_max_suballoc(ch, max_sub);
		if (blk_sz != -1)
		{
			spaces_chunk_set_block_size(ch, (unsigned short)blk_sz);
			spaces_chunk_set_small_block_size(ch, (unsigned short)blk_sz);
		}
	}
	return 1;
}

void chunks_destroy(SpacesChunk *c)
{
	unsigned i;
	for (i = 0; i < g_nchunks; i++)
		if (c[i]) { spaces_chunk_destroy(c[i]); c[i] = NULL; }
}
#endif


#ifndef MALLOCONLY
void *chunk_alloc_fn(SpacesChunk c, unsigned sz)
{ return spaces_chunk_alloc(c, sz, 0); }
void *chunk_realloc_fn(void *p, unsigned sz)
{ return spaces_chunk_realloc(p, sz, 0); }
void chunk_free_fn(void *p)
{ spaces_chunk_free(p); }

void *aligned_alloc_fn(SpacesChunk c, unsigned sz)
{ return spaces_chunk_alloc_aligned(c, sz, 1 << (rand() % 18), 0); }
void *aligned_realloc_fn(void *p, unsigned sz)
{ return spaces_chunk_realloc_aligned(p, sz, 1 << (rand() % 18), 0); }
void aligned_free_fn(void *p)
{ spaces_chunk_free_aligned(p); }

void *fixed_alloc_fn(SpacesChunk c, unsigned sz)
{ (void)sz; return spaces_chunk_alloc_fixed(c); }
void fixed_free_fn(void *p)
{ spaces_chunk_free_fixed(p); }
#else
#define fixed_alloc_fn ((void *(*)(SpacesChunk, unsigned))NULL)
#endif

void *libc_alloc_fn(SpacesChunk c, unsigned sz)
{ (void)c; return malloc(sz); }
void *libc_realloc_fn(void *p, unsigned sz)
{ return realloc(p, sz); }
void libc_free_fn(void *p)
{ free(p); }


void bench_alloc(Arena *arr, SpacesChunk *c,
                 void *(*fn)(SpacesChunk, unsigned), char *tag)
{
	size_t got = 0, h0 = heap_used();
	clock_t t0 = clock();
	time_t  w0 = time(NULL);
	size_t  n;
	unsigned ci;

	for (ci = 0; ci < g_nchunks; ci++)
		for (n = 0; n < g_ncalls; n++)
		{
			unsigned sz = (fn == fixed_alloc_fn) ? g_fixed_sz : rand_size();
			void *p = fn(c[ci], sz);
			if (p) arena_push(&arr[ci], p, sz), got += sz;
		}

	trace(g_out, "\n\n%lu %u-%uB %-18.18s %.2fs (%.4f cpu) "
	      "alloc %ldK heap %ldK overhead %.1f%%",
	      n * (size_t)ci, g_min_blk, g_max_blk, tag,
	      difftime(time(NULL), w0), (double)(clock() - t0) / TICKS_PER_SEC,
	      to_kb(got), to_kb(heap_used() - h0),
	      (double)(got == 0 || heap_used() - h0 <= got ? 0.0 :
	               100.0 * (double)(heap_used() - h0 - got) / got));
}

void bench_realloc(Arena *arr, void *(*fn)(void *, unsigned), char *tag)
{
	size_t got = 0, h0 = heap_used();
	clock_t t0 = clock();
	time_t  w0 = time(NULL);
	size_t  n;
	unsigned ci;

	for (ci = 0; ci < g_nchunks; ci++)
		for (n = 0; n < g_ncalls; n++)
		{
			unsigned sz = rand_size();
			Block *b = arena_pick(&arr[ci]);
			void *p;
			if (b && b->ptr && (p = fn(b->ptr, sz)))
			{
				got -= b->size; arena_remove(&arr[ci], b);
				arena_push(&arr[ci], p, sz); got += sz;
			}
		}

	trace(g_out, "\n%lu %u-%uB %-18.18s %.2fs (%.2f cpu) "
	      "alloc %ldK heap %ldK overhead %.1f%%",
	      n * (size_t)ci, g_min_blk, g_max_blk, tag,
	      difftime(time(NULL), w0), (double)(clock() - t0) / TICKS_PER_SEC,
	      to_kb(got), to_kb(heap_used() - h0),
	      (double)(got == 0 || heap_used() - h0 <= got ? 0.0 :
	               100.0 * (double)(heap_used() - h0 - got) / got));
}

void bench_free(Arena *arr, void (*fn)(void *), char *tag, int drain)
{
	clock_t t0 = clock();
	time_t  w0 = time(NULL);
	size_t  n;
	unsigned ci;

	for (ci = 0; ci < g_nchunks; ci++)
		for (n = 0; drain ? arr[ci].count : n < g_ncalls; n++)
		{
			Block *b = arena_pick(&arr[ci]);
			if (b) { fn(b->ptr); arena_remove(&arr[ci], b); }
		}

	trace(g_out, "\n%lu %-18.18s %.2fs (%.2f cpu)",
	      n * (size_t)ci, tag,
	      difftime(time(NULL), w0), (double)(clock() - t0) / TICKS_PER_SEC);
}

void bench_mixed(Arena *arr, SpacesChunk *c,
                 void *(*alloc_fn)(SpacesChunk, unsigned),
                 void *(*realloc_fn)(void *, unsigned),
                 void (*free_fn)(void *), char *tag)
{
	size_t  got = 0, h0 = heap_used();
	clock_t t0 = clock();
	time_t  w0 = time(NULL);
	size_t  ops = 0, rounds = g_ncalls * 10ul;
	unsigned ci;
	long     steady_left = g_steady_sec;
	int      soaking = 0;

#ifdef ITERATE
	unsigned iter = g_niters;
	while (iter--)
	{
#ifndef PROFILE
		trace(g_out, "\n\npass %d", g_niters - iter);
#if !defined(MALLOCONLY)
		trace(g_out, " [%luK across %lu blocks]",
		      to_kb(spaces_chunk_size(c[0])), spaces_chunk_count(c[0]));
#endif
#endif
#endif
		do
		{
			spaces_chunk_preallocate(spaces_default_chunk, 56, SPACES_BLOCK_VAR_FIXED);

			for (ci = 0; ci < g_nchunks; ci++)
			{
				rounds = g_ncalls * 10ul;
				while (rounds--)
				{
					Block *b;
					switch (rand() % 3)
					{
					case 0:
						if ((b = arena_pick(&arr[ci])) != NULL)
						{
							free_fn(b->ptr);
							got -= b->size;
							arena_remove(&arr[ci], b);
						}
						if (soaking) break;
					case 1:
						if ((b = arena_pick(&arr[ci])) != NULL && realloc_fn)
						{
							unsigned sz = rand_size();
							void *p;
							if ((p = realloc_fn(b->ptr, sz)) != 0)
							{
								got -= b->size; arena_remove(&arr[ci], b);
								arena_push(&arr[ci], p, sz); got += sz;
							}
						}
						if (soaking) break;
					case 2:
						if (arr[ci].count < g_ncalls)
						{
							unsigned sz = (alloc_fn == fixed_alloc_fn)
							    ? g_fixed_sz : rand_size();
							void *p;
							if ((p = alloc_fn(c[ci], sz)) != 0)
								arena_push(&arr[ci], p, sz);
							got += sz;
						}
						if (soaking) break;
					}
					ops++;
				}
			}
#ifdef PROFILE
			chunks_init(arr, c, g_max_sub, g_fixed_blk);
			rounds = g_ncalls * 10ul;
		}
		while (1);
#else
		if (steady_left > 0)
		{
			rounds = 10000;
			if (soaking && difftime(time(NULL), w0) >= (double)steady_left)
				steady_left = 0;
		}

		if (!soaking || steady_left == 0)
		{
			trace(g_out, "\n%lu %u-%uB %-20.20s %.2fs (%.2f cpu) "
			      "alloc %ldK heap %ldK overhead %.1f%%", ops,
			      g_min_blk, g_max_blk, tag,
			      difftime(time(NULL), w0), (double)(clock() - t0) / TICKS_PER_SEC,
			      to_kb(got), to_kb(heap_used() - h0),
			      (double)(got == 0 || heap_used() - h0 <= got ? 0.0 :
			               100.0 * (double)(heap_used() - h0 - got) / got));
		}

		if (steady_left > 0 && !soaking)
		{
			soaking = 1;
			got = 0; h0 = heap_used();
			t0 = clock(); w0 = time(NULL);
			printf("\nsoaking for %lis...", steady_left);
		}
	}
	while (steady_left);
#endif

#if defined(ITERATE) && !defined(PROFILE)
	if (iter)
	{
		bench_free(arr, free_fn, "free", 1);
		got = 0; h0 = heap_used();
		t0 = clock(); w0 = time(NULL);
		ops = 0; rounds = g_ncalls * 10ul;
	}
}
#endif
}


void *worker(void *arg)
{
	unsigned i;
	SpacesChunk *chunks = (SpacesChunk *)
	    ((!g_per_thread && arg) ? arg : malloc(sizeof(SpacesChunk) * g_nchunks));
	Arena *arenas = (Arena *)malloc(sizeof(Arena) * g_nchunks);

	srand(thread_id() % SHRT_MAX);

	if (!chunks || !arenas)
	{
		fprintf(g_out, "\nOOM at startup (chunks=%p arenas=%p)"
		        " — dial back g_nchunks from %u", chunks, arenas, g_nchunks);
		return NULL;
	}
	memset(chunks, 0, sizeof(SpacesChunk) * g_nchunks);
	memset(arenas, 0, sizeof(Arena) * g_nchunks);

	spaces_default_chunk_thread_exclusive(
		SPACES_THREAD_EXCLUSIVE_ON | SPACES_FREE_ON_THREAD_TERM);

	do {
		for (i = 0; i < g_nchunks; i++)
		{
			if (arenas[i].blocks) free(arenas[i].blocks);
			arenas[i].blocks = (Block *)malloc(g_ncalls * sizeof(Block));
		}
	} while (!arenas[i - 1].blocks && (g_ncalls /= 2) != 0);

#ifndef MALLOCONLY
	arena_reset(arenas);
	if (chunks_init(arenas, chunks, g_max_sub, g_fixed_blk))
	{
#ifndef MIXEDONLY
		bench_alloc(arenas, chunks, chunk_alloc_fn, "chunk_alloc");
		bench_realloc(arenas, chunk_realloc_fn, "chunk_realloc");
		bench_free(arenas, chunk_free_fn, "chunk_free", 0);
		trace(g_out, " ok");
		if (chunks_init(arenas, chunks, g_max_sub, g_fixed_blk))
#endif
		{
			bench_mixed(arenas, chunks, chunk_alloc_fn, chunk_realloc_fn,
			            chunk_free_fn, "chunk alloc/free/realloc");
			trace(g_out, " ok");
		}
	}
	chunks_destroy(chunks);

	arena_reset(arenas);
	if (chunks_init(arenas, chunks, g_max_sub, g_fixed_blk))
	{
#ifndef MIXEDONLY
		bench_alloc(arenas, chunks, aligned_alloc_fn, "aligned_alloc");
		bench_realloc(arenas, aligned_realloc_fn, "aligned_realloc");
		bench_free(arenas, aligned_free_fn, "aligned_free", 0);
		trace(g_out, " ok");
		if (chunks_init(arenas, chunks, g_max_sub, g_fixed_blk))
#endif
			bench_mixed(arenas, chunks, chunk_alloc_fn, chunk_realloc_fn,
			            chunk_free_fn, "aligned mixed");
	}
	chunks_destroy(chunks);

#if !defined(PROFILE) && !defined(BENCHMARK)
	g_fixed_sz = min(0x0780,
	    (unsigned short)((g_max_blk - g_min_blk) / 2 + g_min_blk));
	arena_reset(arenas);
	if (chunks_init(arenas, chunks, g_max_sub, g_fixed_sz))
	{
#ifndef MIXEDONLY
		bench_alloc(arenas, chunks, fixed_alloc_fn, "fixed_alloc");
		bench_free(arenas, fixed_free_fn, "fixed_free", 0);
		if (chunks_init(arenas, chunks, g_max_sub, g_fixed_sz))
#endif
			bench_mixed(arenas, chunks, fixed_alloc_fn, NULL, fixed_free_fn,
			            "fixed mixed");
	}
	chunks_destroy(chunks);
#endif
#endif

#if !defined(PROFILE) && !defined(BENCHMARK)
	arena_reset(arenas);
#if !defined(MALLOCONLY)
	if (spaces_default_chunk)
	{
		if (g_max_sub)
			spaces_chunk_set_max_suballoc(spaces_default_chunk, g_max_sub);
		if (g_fixed_blk != -1)
		{
			spaces_chunk_set_block_size(spaces_default_chunk, (unsigned short)g_fixed_blk);
			spaces_chunk_set_small_block_size(spaces_default_chunk, (unsigned short)g_fixed_blk);
		}
	}
	else if (g_fixed_blk != -1)
		spaces_default_block_size = g_fixed_blk;
	*chunks = spaces_init_default_chunk();
#endif
#ifndef MIXEDONLY
	bench_alloc(arenas, chunks, libc_alloc_fn, "malloc");
	bench_realloc(arenas, libc_realloc_fn, "realloc");
	bench_free(arenas, libc_free_fn, "free", 0);
#endif
#if !defined(MALLOCONLY)
	spaces_chunk_shrink(spaces_default_chunk);
#endif
	bench_mixed(arenas, chunks, libc_alloc_fn, libc_realloc_fn,
	            libc_free_fn, "malloc/free/realloc");
	bench_free(arenas, libc_free_fn, "free", 1);
#endif

	return NULL;
}


int main(int argc, char *argv[])
{
	clock_t t0;
	time_t  w0;
	size_t  h0;

	TICKS_PER_SEC = CLOCKS_PER_SEC;
	spaces_init();
	setbuf(stdout, NULL);

	g_in  = (argc > 1) ? fopen(argv[1], "r") : stdin;
	g_out = (argc > 2) ? fopen(argv[2], "w") : stdout;
	valloc(100);

#ifdef ITERATE
	g_niters = (unsigned)prompt("rounds", g_niters, 'u');
#endif
#ifndef MALLOCONLY
	g_nchunks = (unsigned)prompt("chunks", g_nchunks, 'u');
#endif
	g_ncalls      = prompt("ops/chunk", g_ncalls, 'u');
	g_min_blk     = (unsigned)prompt("floor bytes", g_min_blk, 'u');
	g_max_blk     = (unsigned)prompt("ceiling bytes", g_max_blk, 'u');
	g_fixed_blk   = (short)prompt("fixed-size (-1=auto)", g_fixed_blk, 'i');
	g_max_sub     = (unsigned)prompt("max suballoc (0=auto)", g_max_sub, 'u');
	g_free_thresh = (unsigned)prompt("free threshold K (0=auto)", g_free_thresh, 'u');
	if (g_free_thresh)
		spaces_chunk_set_free_bytes(spaces_default_chunk, 1024L * g_free_thresh);
	g_steady_sec  = (long)prompt("soak sec (0=off)", g_steady_sec, 'u');
	spaces_default_block_size = g_fixed_blk;

	g_nthreads = (unsigned)prompt("workers", num_cpus() + 1, 'u');
	if (g_nthreads < 1) g_nthreads = 1;
	g_ncalls /= g_nthreads;

	{
		pthread_t *tids = malloc(sizeof(pthread_t) * g_nthreads);
		unsigned i;

		h0 = heap_used();
		t0 = clock();
		w0 = time(NULL);

		if (tids)
		{
			for (i = 0; i < g_nthreads; i++)
				if (!(tids[i] = spawn_thread(worker, NULL)))
				{
					fprintf(g_out, "\nworker #%d refused to launch", i);
					break;
				}
			join_threads(tids, g_nthreads);
			free(tids);
		}
	}

	trace(g_out, "\n");
	fprintf(g_out, "\n--- %d workers, %.2fs wall, %.4fs CPU ---\n",
	        g_nthreads, difftime(time(NULL), w0),
	        (double)(clock() - t0) / TICKS_PER_SEC);
	trace(g_out, "heap footprint: %ldK\n", to_kb(heap_used() - h0));

	if (g_in  != stdin)  fclose(g_in);
	if (g_out != stdout) fclose(g_out);
	return 0;
}
