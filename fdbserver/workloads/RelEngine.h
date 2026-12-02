/*
 * RelEngine.h — RFD66606 Plan E: the hidama relational-logic engine (host-side, the design's "engine's
 * lower shim"). Evaluate a goal — a predicate with a bound/unbound argument pattern — against RULES and
 * EDB FACTS stored as data in FoundationDB. Goal-directed (top-down / SLD), fuel-bounded, and
 * DETERMINISTIC: every FDB read is key-ordered and every container iterated is a vector, so the whole
 * evaluation is bit-identical under Sim2/BUGGIFY. This is the fixed, generic engine — rules are data, so
 * new "methods" (web_serve, rebac_apply, content_type) are stored rules, never new engine code.
 *
 * Stage 1 scope: conjunctive rules (head :- lit1, lit2, ...) over functional binary EDB relations plus
 * the `ext_of` builtin — enough to evaluate `content_type` as a stored 2-literal rule. The term/rule
 * model and the solver generalize to web_serve/rebac_apply in later stages.
 *
 * Keyspaces (FDB string tuples; the engine owns key encoding):
 *   ("edb", <relation>, <arg0>)  -> <arg1>     a functional binary EDB fact (e.g. mime: ext -> type)
 *   ("rule", <headPred>, <id>)   -> <serialized Rule>   an IDB rule (see RelEngine.cpp for the format)
 */
#ifndef FDBSERVER_RELENGINE_H
#define FDBSERVER_RELENGINE_H
#pragma once

#include "fdbclient/NativeAPI.h"

struct RelEngine {
	// Evaluate predicate(argumentPattern): each entry of `argumentPattern` is a bound argument (present)
	// or an output variable (absent). Appends one tuple per solution to `solutions` — the full argument
	// list with the output positions filled. `fuel` bounds the derivation (rule-expansion steps) so
	// recursion can't diverge. Async: co_awaits the FDB reads for facts and sub-goals, on the ambient
	// transaction.
	static Future<Void> query(Transaction* transaction,
	                          StringRef predicate,
	                          std::vector<Optional<Value>> const& argumentPattern,
	                          std::vector<std::vector<Value>>& solutions,
	                          int fuel = 10000);
};

#endif // FDBSERVER_RELENGINE_H
