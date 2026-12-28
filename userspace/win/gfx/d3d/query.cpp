/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * query.cpp: Direct3D's queries may overlap, OpenGL counts one of a kind at a
 * time. So a new piece begins whenever a query of that kind begins or ends,
 * and each query is the sum of the pieces that lie in it.
 */
#include "gpu.h"

#include <chrono>

namespace rxd3d {

static const GLenum targets[SERIES] = {
	GL_SAMPLES_PASSED,
	GL_VERTICES_SUBMITTED, GL_PRIMITIVES_SUBMITTED, GL_VERTEX_SHADER_INVOCATIONS, GL_GEOMETRY_SHADER_INVOCATIONS, GL_GEOMETRY_SHADER_PRIMITIVES_EMITTED, GL_CLIPPING_INPUT_PRIMITIVES,
	GL_CLIPPING_OUTPUT_PRIMITIVES, GL_FRAGMENT_SHADER_INVOCATIONS, GL_TESS_CONTROL_SHADER_PATCHES, GL_TESS_EVALUATION_SHADER_INVOCATIONS, GL_COMPUTE_SHADER_INVOCATIONS,
	GL_PRIMITIVES_GENERATED, GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, GL_PRIMITIVES_GENERATED, GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN,
	GL_PRIMITIVES_GENERATED, GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, GL_PRIMITIVES_GENERATED, GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN,
	GL_TIMESTAMP,
};
static GLuint Stream(uint32_t s) { return s < 12 ? 0 : (s - 12) / 2; }

void Gpu::Drop(Part *p)
{
	if (--p->uses)
		return;
	unused[p->series].push_back(p->name);
	delete p;
}

// ends the piece that is being counted, and begins the next one if somebody listens
void Gpu::Split(uint32_t s, bool on)
{
	Series &q = series[s];
	if (Part *p = q.part) {
		gl.EndQueryIndexed(targets[s], Stream(s));
		for (std::vector<Part *> *l : q.listeners) {
			l->push_back(p);
			p->uses++;
		}
		Drop(p);
		q.part = nullptr;
	}
	if (!on)
		return;
	GLuint name;
	if (unused[s].empty()) {
		gl.GenQueries(1, &name);	// Mesa's glCreateQueries does not know the statistics
	} else {
		name = unused[s].back();
		unused[s].pop_back();
	}
	q.part = new Part{ name, s, 1 };
	gl.BeginQueryIndexed(targets[s], Stream(s), name);
}

void Gpu::Listen(uint32_t s, std::vector<Part *> *l)
{
	Split(s, false);
	series[s].listeners.push_back(l);
	Split(s, true);
}

void Gpu::Unlisten(uint32_t s, std::vector<Part *> *l)
{
	Split(s, false);
	std::vector<std::vector<Part *> *> &all = series[s].listeners;
	for (size_t i = all.size(); i-- > 0;)
		if (all[i] == l)
			all.erase(all.begin() + (ptrdiff_t)i);
	if (!all.empty())
		Split(s, true);
}

uint64_t Gpu::Sum(std::vector<Part *> *parts)
{
	uint64_t sum = 0;
	for (Part *p : *parts) {
		GLuint64 n = 0;
		gl.GetQueryObjectui64v(p->name, GL_QUERY_RESULT, &n);
		sum += n;
		Drop(p);
	}
	parts->clear();
	return sum;
}

void Gpu::Begin(Query *q)
{
	if (q->counting)	// begun again without an end: the first beginning does not count
		for (uint32_t s = q->from; s < q->to; s++)
			Unlisten(s, &q->parts[s]);
	for (uint32_t s = q->from; s < q->to; s++) {
		for (Part *p : q->parts[s])
			Drop(p);
		q->parts[s].clear();
		Listen(s, &q->parts[s]);
	}
	q->counting = q->from < q->to;
}

void Gpu::End(Query *q)
{
	const uint64_t number = ++q->ended;
	switch (q->desc.Query) {
	case D3D11_QUERY_EVENT:
		q->result[0] = 1;
		Land(&q->answered, number, nullptr, q);
		return;
	case D3D11_QUERY_TIMESTAMP_DISJOINT:
		q->result[0] = 1000000000;
		q->result[1] = 0;
		q->answered = number;
		return;
	case D3D11_QUERY_TIMESTAMP: {
		GLuint name;
		if (unused[TIMESTAMPS].empty()) {
			gl.GenQueries(1, &name);
		} else {
			name = unused[TIMESTAMPS].back();
			unused[TIMESTAMPS].pop_back();
		}
		gl.QueryCounter(name, GL_TIMESTAMP);
		pending.emplace_back();
		pending.back().query = q;
		pending.back().number = number;
		pending.back().serial = ++queries;
		pending.back().parts[TIMESTAMPS].push_back(new Part{ name, TIMESTAMPS, 1 });
		return;
	}
	default: break;
	}
	pending.emplace_back();
	Pending &p = pending.back();
	p.query = q;
	p.number = number;
	p.serial = ++queries;
	for (uint32_t s = q->from; s < q->to; s++) {
		if (q->counting)
			Unlisten(s, &q->parts[s]);
		p.parts[s].swap(q->parts[s]);
	}
	q->counting = false;
}

bool Gpu::Answer(Pending &p, bool wait)
{
	Query *q = p.query;
	if (!wait)
		for (uint32_t s = q->from; s < q->to; s++)
			for (const Part *x : p.parts[s]) {
				GLuint there = 0;
				gl.GetQueryObjectuiv(x->name, GL_QUERY_RESULT_AVAILABLE, &there);
				if (!there)
					return false;
			}
	switch (q->desc.Query) {
	case D3D11_QUERY_OCCLUSION: q->result[0] = Sum(&p.parts[0]); break;
	case D3D11_QUERY_TIMESTAMP: q->result[0] = Sum(&p.parts[TIMESTAMPS]); break;
	case D3D11_QUERY_OCCLUSION_PREDICATE: q->result[0] = Sum(&p.parts[0]) != 0; break;
	case D3D11_QUERY_PIPELINE_STATISTICS:
		for (uint32_t i = 0; i < 11; i++)
			q->result[i] = Sum(&p.parts[1 + i]);
		break;
	default: {
		const uint64_t needed = Sum(&p.parts[q->from]), written = Sum(&p.parts[q->from + 1]);
		const bool overflow = q->desc.Query == D3D11_QUERY_SO_OVERFLOW_PREDICATE || (q->desc.Query >= D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0 && (q->desc.Query - D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0) % 2 == 0);
		q->result[0] = overflow ? needed > written : written;
		q->result[1] = needed;
		break;
	}
	}
	q->answered.store(p.number);
	return true;
}

void Gpu::PollQueries()
{
	while (!pending.empty() && Answer(pending.front(), false))
		pending.pop_front();
}

bool Gpu::Predicated()
{
	Query *q = now.predicate;
	if (!q)
		return false;
	if (q->answered < q->ended) {
		if (q->desc.MiscFlags & D3D11_QUERY_MISC_PREDICATEHINT) {
			PollQueries();
			if (q->answered < q->ended)
				return false;		// drawing needlessly is allowed
		}
		while (!pending.empty() && q->answered < q->ended) {
			Answer(pending.front(), true);
			pending.pop_front();
		}
	}
	return (q->result[0] != 0) == now.predicatevalue;
}

void Query::Free(Gpu &g)
{
	g.Forget(this);
}

void Gpu::Forget(Query *q)
{
	Unland(q);
	if (q->counting)
		for (uint32_t s = q->from; s < q->to; s++)
			Unlisten(s, &q->parts[s]);
	for (std::vector<Part *> &l : q->parts)
		for (Part *p : l)
			Drop(p);
	for (size_t i = pending.size(); i-- > 0;)
		if (pending[i].query == q) {
			for (std::vector<Part *> &l : pending[i].parts)
				for (Part *p : l)
					Drop(p);
			pending.erase(pending.begin() + (ptrdiff_t)i);
		}
	if (now.predicate == q)
		now.predicate = nullptr;
}

}
