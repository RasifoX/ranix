/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * stream.h: how work reaches the draw thread.
 *
 * One thread owns the OpenGL context. Everybody else writes commands, small
 * closures one behind the other in chunks of memory; the draw thread runs the
 * chunks in the order they were sent. A command list of a deferred context is
 * a row of chunks that is run where the list is executed, as often as wanted.
 */
#ifndef RANIX_WIN_D3D_STREAM_H
#define RANIX_WIN_D3D_STREAM_H

#include <new>
#include <stdint.h>
#include <stdlib.h>
#include <type_traits>
#include <vector>

namespace rxd3d {

class Gpu;
class Object;

struct Command {
	void (*run)(const Command *, Gpu &);
	uint32_t size;
};
template<class F> struct Closure : Command {
	F f;
	explicit Closure(const F &g) : f(g)
	{
		run = [](const Command *c, Gpu &gpu) { static_cast<const Closure *>(c)->f(gpu); };
		size = Bytes();
	}
	static constexpr uint32_t Bytes() { return (sizeof(Closure) + 15) & ~15u; }
};

struct Chunk {
	static constexpr uint32_t SIZE = 32 * 1024 - 96;
	Chunk *next = nullptr;
	uint64_t number = 0;			// in the order of sending, from 1
	uint32_t used = 0;
	size_t bytes = 0;
	std::vector<void *> blocks;		// what its commands point to and did not fit
	std::vector<Object *> dead;		// no command after this chunk names them
	alignas(16) uint8_t data[SIZE];

	void Run(Gpu &gpu) const
	{
		for (uint32_t at = 0; at < used;) {
			const Command *c = (const Command *)(data + at);
			at += c->size;
			if (c->run)
				c->run(c, gpu);
		}
	}
	void Clear()
	{
		for (void *p : blocks)
			free(p);
		blocks.clear();
		used = 0;
		bytes = 0;
	}
};

class Stream {
public:
	virtual ~Stream() {}

	// F must be plain data: it is run from where it lies, perhaps more than once
	template<class F> void Emit(const F &f)
	{
		static_assert(std::is_trivially_destructible<F>::value && std::is_trivially_copyable<F>::value && alignof(F) <= 16, "a command is plain data");
		static_assert(Closure<F>::Bytes() <= LARGEST, "a command is small");
		new (Room(Closure<F>::Bytes())) Closure<F>(f);
	}

	// memory that lives as long as the command emitted next
	void *Data(size_t n)
	{
		const uint32_t need = ((uint32_t)n + 15) & ~15u;
		if (n <= INLINE) {
			if (chunk->used + 16 + need + LARGEST > Chunk::SIZE)
				Full();
			Command *skip = (Command *)Room(16 + need);
			skip->run = nullptr;
			skip->size = 16 + need;
			return (uint8_t *)skip + 16;
		}
		if (chunk->used + LARGEST > Chunk::SIZE)
			Full();
		void *p = malloc(n);
		chunk->blocks.push_back(p);
		chunk->bytes += n;
		return p;
	}
	bool Empty() const { return !chunk->used; }
	uint32_t Used() const { return chunk->used; }

protected:
	static constexpr uint32_t LARGEST = 512, INLINE = 4096;
	virtual void Full() = 0;		// gives the chunk away and takes an empty one
	Chunk *chunk = nullptr;

private:
	void *Room(uint32_t n)
	{
		if (chunk->used + n > Chunk::SIZE)
			Full();
		void *p = chunk->data + chunk->used;
		chunk->used += n;
		return p;
	}
};

}

#endif
