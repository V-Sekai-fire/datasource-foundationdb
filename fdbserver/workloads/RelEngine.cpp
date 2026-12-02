/*
 * RelEngine.cpp — the Plan E relational-logic evaluator. See RelEngine.h.
 *
 * Rule serialization (the value stored under ("rule", headPred, id)):
 *   Rule    := u8 nbody, Literal head, Literal body[nbody]
 *   Literal := u8 predLen, pred[predLen], u8 nargs, Term args[nargs]
 *   Term    := u8 kind; kind 0 (var) => u8 varIdx; kind 1 (const) => u16 len (LE), bytes[len]
 * Variables are small per-rule indices; the solver keeps one binding slot per index.
 */
#include "RelEngine.h"
#include "flow/Trace.h"

namespace {

struct Term {
	bool isVar = false;
	int var = 0;
	Value konst;
};
struct Literal {
	std::string pred;
	std::vector<Term> args;
};
struct Rule {
	Literal head;
	std::vector<Literal> body;
	int nvars = 0;
};

// --- FDB string-tuple encoding (the engine owns keys; 0x00 escaped as 0x00 0xff) -----------------
void encElem(std::string& s, StringRef e) {
	s.push_back('\x02');
	for (int i = 0; i < e.size(); i++) {
		s.push_back((char)e[i]);
		if (e[i] == 0) s.push_back('\xff');
	}
	s.push_back('\x00');
}
Key packTuple(std::vector<StringRef> const& elems) {
	std::string s;
	for (auto const& e : elems) encElem(s, e);
	return Key(StringRef(s));
}

// --- Rule deserialization ------------------------------------------------------------------------
struct Reader {
	const uint8_t* p;
	const uint8_t* end;
	bool ok = true;
	uint8_t u8() { if (p >= end) { ok = false; return 0; } return *p++; }
	uint16_t u16() { uint16_t lo = u8(), hi = u8(); return (uint16_t)(lo | (hi << 8)); }
	StringRef bytes(int n) {
		if (p + n > end) { ok = false; return StringRef(); }
		StringRef r(p, n);
		p += n;
		return r;
	}
};
Term readTerm(Reader& r, int& nvars) {
	Term t;
	uint8_t kind = r.u8();
	if (kind == 0) {
		t.isVar = true;
		t.var = r.u8();
		if (t.var + 1 > nvars) nvars = t.var + 1;
	} else {
		t.isVar = false;
		t.konst = Value(r.bytes(r.u16()));
	}
	return t;
}
Literal readLiteral(Reader& r, int& nvars) {
	Literal l;
	int pl = r.u8();
	StringRef pb = r.bytes(pl);
	l.pred.assign((const char*)pb.begin(), pb.size());
	int na = r.u8();
	for (int i = 0; i < na && r.ok; i++) l.args.push_back(readTerm(r, nvars));
	return l;
}
bool deserializeRule(ValueRef v, Rule& out) {
	Reader r{ v.begin(), v.end() };
	int nbody = r.u8();
	out.head = readLiteral(r, out.nvars);
	for (int i = 0; i < nbody && r.ok; i++) out.body.push_back(readLiteral(r, out.nvars));
	return r.ok;
}

// --- bindings + the `ext_of` builtin -------------------------------------------------------------
using Env = std::vector<Optional<Value>>;

Optional<Value> resolve(Term const& t, Env const& env) {
	if (!t.isVar) return t.konst;
	if (t.var < (int)env.size()) return env[t.var];
	return Optional<Value>();
}
// Extension after the last '.' of `path`; empty if none. Deterministic, pure.
Value extOf(ValueRef path) {
	int dot = -1;
	for (int i = 0; i < path.size(); i++)
		if (path[i] == '.') dot = i;
	if (dot < 0 || dot + 1 >= path.size()) return Value(StringRef());
	return Value(StringRef(path.begin() + dot + 1, path.size() - dot - 1));
}

} // namespace

// Forward decls for the mutually-recursive coroutines (Rule/Env by value: coroutine-frame safety).
static Future<Void> query_impl(Transaction* tr, StringRef pred, std::vector<Optional<Value>> const& pattern,
                               std::vector<std::vector<Value>>& results, int* fuel);
static Future<Void> solveFrom(Transaction* tr, Rule rule, int i, Env env,
                              std::vector<std::vector<Value>>& results, int* fuel);

// Solve goal pred(pattern) over rules + EDB. Appends full-arg solution tuples to `results`.
Future<Void> RelEngine::query(Transaction* tr, StringRef pred, std::vector<Optional<Value>> const& pattern,
                              std::vector<std::vector<Value>>& results, int fuel) {
	int fuelStore = fuel;
	co_await query_impl(tr, pred, pattern, results, &fuelStore);
}

// (query delegates to query_impl so the fuel lives in one place and recursion shares it.)
static Future<Void> query_impl(Transaction* tr, StringRef pred, std::vector<Optional<Value>> const& pattern,
                               std::vector<std::vector<Value>>& results, int* fuel) {
	if (*fuel <= 0) co_return;
	--*fuel;

	// Load any rules whose head predicate is `pred`: range over ("rule", pred, *).
	Key begin = packTuple({ "rule"_sr, pred });
	RangeResult rules = co_await tr->getRange(KeyRangeRef(begin, strinc(begin)), 1000);

	if (rules.size() > 0) {
		for (auto const& kv : rules) {
			Rule rule;
			if (!deserializeRule(kv.value, rule)) continue;
			if (rule.head.args.size() != pattern.size()) continue;
			// Unify the head with the bound pattern positions.
			Env env(rule.nvars);
			bool ok = true;
			for (int a = 0; a < (int)pattern.size() && ok; a++) {
				if (!pattern[a].present()) continue; // output position: head var filled by the body
				Term const& h = rule.head.args[a];
				if (h.isVar) {
					if (env[h.var].present() && env[h.var].get() != pattern[a].get()) ok = false;
					else env[h.var] = pattern[a];
				} else if (h.konst != pattern[a].get()) {
					ok = false;
				}
			}
			if (ok) co_await solveFrom(tr, rule, 0, env, results, fuel);
		}
		co_return;
	}

	// No rules: `pred` is a functional binary EDB relation ("edb", pred, arg0) -> arg1.
	if (pattern.size() == 2 && pattern[0].present() && !pattern[1].present()) {
		Optional<Value> v = co_await tr->get(packTuple({ "edb"_sr, pred, pattern[0].get() }));
		if (v.present()) results.push_back({ pattern[0].get(), v.get() });
	}
	co_return;
}

// Solve the rule body from literal i under env; on completion snapshot the head's bound args as a result.
static Future<Void> solveFrom(Transaction* tr, Rule rule, int i, Env env,
                              std::vector<std::vector<Value>>& results, int* fuel) {
	if (*fuel <= 0) co_return;
	if (i == (int)rule.body.size()) {
		std::vector<Value> tuple;
		for (Term const& h : rule.head.args) {
			Optional<Value> rv = resolve(h, env);
			tuple.push_back(rv.present() ? rv.get() : Value(StringRef()));
		}
		results.push_back(std::move(tuple));
		co_return;
	}
	Literal const& lit = rule.body[i];

	// Builtin: ext_of(Path, Ext) — Path must be bound; bind Ext, continue.
	if (lit.pred == "ext_of" && lit.args.size() == 2) {
		Optional<Value> path = resolve(lit.args[0], env);
		if (!path.present()) co_return;
		Value e = extOf(path.get());
		Term const& out = lit.args[1];
		if (out.isVar) {
			Optional<Value> saved = env[out.var];
			env[out.var] = e;
			co_await solveFrom(tr, rule, i + 1, env, results, fuel);
			env[out.var] = saved;
		} else if (out.konst == e) {
			co_await solveFrom(tr, rule, i + 1, env, results, fuel);
		}
		co_return;
	}

	// Relation literal: build a sub-pattern from the resolved args, solve it, bind outputs, continue.
	std::vector<Optional<Value>> sub;
	for (Term const& t : lit.args) sub.push_back(resolve(t, env));
	std::vector<std::vector<Value>> subResults;
	co_await query_impl(tr, StringRef(lit.pred), sub, subResults, fuel);
	for (auto const& row : subResults) {
		if (row.size() != lit.args.size()) continue;
		Env env2 = env;
		bool ok = true;
		for (int a = 0; a < (int)lit.args.size() && ok; a++) {
			Term const& t = lit.args[a];
			if (t.isVar) {
				if (env2[t.var].present() && env2[t.var].get() != row[a]) ok = false;
				else env2[t.var] = row[a];
			} else if (t.konst != row[a]) {
				ok = false;
			}
		}
		if (ok) co_await solveFrom(tr, rule, i + 1, env2, results, fuel);
	}
	co_return;
}
