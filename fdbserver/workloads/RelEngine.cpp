/*
 * RelEngine.cpp — the Plan E relational-logic evaluator. See RelEngine.h.
 *
 * Rule serialization (the value stored under ("rule", headPredicate, id)):
 *   Rule     := u8 bodyCount, Literal head, Literal body[bodyCount]
 *   Literal  := u8 predicateLength, predicate[predicateLength], u8 argumentCount, Term argument[argumentCount]
 *   Term     := u8 kind; kind 0 (variable) => u8 variableIndex; kind 1 (constant) => u16 length, bytes[length]
 * Variables are small per-rule indices; the solver keeps one binding slot per index.
 */
#include "RelEngine.h"
#include "flow/Trace.h"

namespace {

struct Term {
	bool isVariable = false;
	int variableIndex = 0;
	Value constant;
};
struct Literal {
	std::string predicate;
	std::vector<Term> arguments;
};
struct Rule {
	Literal head;
	std::vector<Literal> body;
	int variableCount = 0;
};

// --- FDB string-tuple encoding (the engine owns keys; 0x00 escaped as 0x00 0xff) -----------------
void encodeElement(std::string& out, StringRef element) {
	out.push_back('\x02');
	for (int i = 0; i < element.size(); i++) {
		out.push_back((char)element[i]);
		if (element[i] == 0)
			out.push_back('\xff');
	}
	out.push_back('\x00');
}
// Decode the one string tuple element that `key` adds after `prefix` (reverses encodeElement: a 0x02
// tag, bytes with 0x00 escaped as 0x00 0xff, a 0x00 terminator). Used to read a relation's enumerated
// argument back out of a ranged key.
Value decodeTrailingElement(KeyRef key, KeyRef prefix) {
	if (key.size() < prefix.size() + 1 || key[prefix.size()] != '\x02')
		return Value(StringRef());
	std::string out;
	for (int i = prefix.size() + 1; i < key.size();) {
		uint8_t byte = key[i];
		if (byte == 0x00) {
			if (i + 1 < key.size() && (uint8_t)key[i + 1] == 0xff) {
				out.push_back('\x00');
				i += 2;
				continue;
			}
			break; // terminator
		}
		out.push_back((char)byte);
		i++;
	}
	return Value(StringRef(out));
}
Key encodeTuple(std::vector<StringRef> const& elements) {
	std::string encoded;
	for (StringRef element : elements)
		encodeElement(encoded, element);
	return Key(StringRef(encoded));
}

// --- Rule deserialization ------------------------------------------------------------------------
struct ByteReader {
	const uint8_t* position;
	const uint8_t* end;
	bool ok = true;
	uint8_t readByte() {
		if (position >= end) {
			ok = false;
			return 0;
		}
		return *position++;
	}
	uint16_t readUint16() {
		uint16_t low = readByte(), high = readByte();
		return (uint16_t)(low | (high << 8));
	}
	StringRef readBytes(int count) {
		if (position + count > end) {
			ok = false;
			return StringRef();
		}
		StringRef result(position, count);
		position += count;
		return result;
	}
};
Term readTerm(ByteReader& reader, int& variableCount) {
	Term term;
	uint8_t kind = reader.readByte();
	if (kind == 0) {
		term.isVariable = true;
		term.variableIndex = reader.readByte();
		if (term.variableIndex + 1 > variableCount)
			variableCount = term.variableIndex + 1;
	} else {
		term.isVariable = false;
		term.constant = Value(reader.readBytes(reader.readUint16()));
	}
	return term;
}
Literal readLiteral(ByteReader& reader, int& variableCount) {
	Literal literal;
	int predicateLength = reader.readByte();
	StringRef predicateBytes = reader.readBytes(predicateLength);
	literal.predicate.assign((const char*)predicateBytes.begin(), predicateBytes.size());
	int argumentCount = reader.readByte();
	for (int i = 0; i < argumentCount && reader.ok; i++)
		literal.arguments.push_back(readTerm(reader, variableCount));
	return literal;
}
bool deserializeRule(ValueRef serialized, Rule& out) {
	ByteReader reader{ serialized.begin(), serialized.end() };
	int bodyCount = reader.readByte();
	out.head = readLiteral(reader, out.variableCount);
	for (int i = 0; i < bodyCount && reader.ok; i++)
		out.body.push_back(readLiteral(reader, out.variableCount));
	return reader.ok;
}

// --- bindings + the `extensionOf` builtin --------------------------------------------------------
using Bindings = std::vector<Optional<Value>>;

Optional<Value> resolveTerm(Term const& term, Bindings const& bindings) {
	if (!term.isVariable)
		return term.constant;
	if (term.variableIndex < (int)bindings.size())
		return bindings[term.variableIndex];
	return Optional<Value>();
}
// Extension after the last '.' of `path`; empty if none. Deterministic, pure.
Value extensionOf(ValueRef path) {
	int dotIndex = -1;
	for (int i = 0; i < path.size(); i++)
		if (path[i] == '.')
			dotIndex = i;
	if (dotIndex < 0 || dotIndex + 1 >= path.size())
		return Value(StringRef());
	return Value(StringRef(path.begin() + dotIndex + 1, path.size() - dotIndex - 1));
}

} // namespace

// Forward decls for the mutually-recursive coroutines (Rule/Bindings by value: coroutine-frame safety).
// `depth` bounds rule-expansion nesting: it decrements once per sub-goal, and rules stop expanding at 0,
// so a recursive rule over a cyclic graph terminates by the bound rather than only by fuel. A query at
// depth D sees every fact reachable within D derivation hops — the Zanzibar bounded edge walk.
static Future<Void> evaluateGoal(Transaction* transaction,
                                 StringRef predicate,
                                 std::vector<Optional<Value>> const& argumentPattern,
                                 std::vector<std::vector<Value>>& solutions,
                                 int* fuelRemaining,
                                 int depth);
static Future<Void> continueBody(Transaction* transaction,
                                 Rule rule,
                                 int literalIndex,
                                 Bindings bindings,
                                 std::vector<std::vector<Value>>& solutions,
                                 int* fuelRemaining,
                                 int depth);

// The recursion-nesting bound for a query. Generous versus any REBAC group-nesting depth, and the
// terminating guard on a cyclic relation; fuel remains the secondary hard cap on total work.
static const int DEFAULT_DEPTH = 32;

// Solve predicate(argumentPattern) over rules + facts. Appends full-argument solution tuples, as a set:
// recursive re-derivation and the rule/fact union both yield duplicates, so identical tuples are folded
// with a deterministic order-preserving pass (never a hash set, which would break Unseed).
Future<Void> RelEngine::query(Transaction* transaction,
                              StringRef predicate,
                              std::vector<Optional<Value>> const& argumentPattern,
                              std::vector<std::vector<Value>>& solutions,
                              int fuel) {
	int fuelRemaining = fuel;
	std::vector<std::vector<Value>> raw;
	co_await evaluateGoal(transaction, predicate, argumentPattern, raw, &fuelRemaining, DEFAULT_DEPTH);
	for (std::vector<Value> const& candidate : raw) {
		bool seen = false;
		for (std::vector<Value> const& kept : solutions)
			if (kept == candidate) {
				seen = true;
				break;
			}
		if (!seen)
			solutions.push_back(candidate);
	}
}

// Evaluate one goal: expand matching rules (an IDB predicate) AND resolve stored facts (an EDB
// predicate), unioning both. A predicate may be both — a REBAC relation like `member` has base facts and
// a recursive rule — so the two are never exclusive. `depth` bounds rule nesting; facts resolve at any
// depth. The caller folds duplicates.
static Future<Void> evaluateGoal(Transaction* transaction,
                                 StringRef predicate,
                                 std::vector<Optional<Value>> const& argumentPattern,
                                 std::vector<std::vector<Value>>& solutions,
                                 int* fuelRemaining,
                                 int depth) {
	if (*fuelRemaining <= 0)
		co_return;
	--*fuelRemaining;

	// Expand rules whose head predicate is `predicate` (range over ("rule", predicate, *)) while the
	// depth budget allows — the terminating guard for recursive rules on cyclic data.
	if (depth > 0) {
		Key rangeBegin = encodeTuple({ "rule"_sr, predicate });
		RangeResult rules = co_await transaction->getRange(KeyRangeRef(rangeBegin, strinc(rangeBegin)), 1000);
		for (KeyValueRef const& ruleRow : rules) {
			Rule rule;
			if (!deserializeRule(ruleRow.value, rule))
				continue;
			if (rule.head.arguments.size() != argumentPattern.size())
				continue;
			// Unify the head with the bound pattern positions.
			Bindings bindings(rule.variableCount);
			bool unified = true;
			for (int argument = 0; argument < (int)argumentPattern.size() && unified; argument++) {
				if (!argumentPattern[argument].present())
					continue; // output position: the head variable is filled by the body
				Term const& headArgument = rule.head.arguments[argument];
				if (headArgument.isVariable) {
					if (bindings[headArgument.variableIndex].present() &&
					    bindings[headArgument.variableIndex].get() != argumentPattern[argument].get())
						unified = false;
					else
						bindings[headArgument.variableIndex] = argumentPattern[argument];
				} else if (headArgument.constant != argumentPattern[argument].get()) {
					unified = false;
				}
			}
			if (unified)
				co_await continueBody(transaction, rule, 0, bindings, solutions, fuelRemaining, depth);
		}
	}

	// Also resolve `predicate` as a stored binary EDB relation, multi-valued and index-enumerable. A fact
	// rel(a, b) is the tuple key ("edb", rel, a, b) plus its reverse ("edbr", rel, b, a), both with an
	// empty value, so the relation is enumerable from either bound argument (a Zanzibar reverse index).
	if (argumentPattern.size() == 2) {
		bool firstBound = argumentPattern[0].present();
		bool secondBound = argumentPattern[1].present();
		if (firstBound && secondBound) {
			Optional<Value> point = co_await transaction->get(
			    encodeTuple({ "edb"_sr, predicate, argumentPattern[0].get(), argumentPattern[1].get() }));
			if (point.present())
				solutions.push_back({ argumentPattern[0].get(), argumentPattern[1].get() });
		} else if (firstBound) {
			Key prefix = encodeTuple({ "edb"_sr, predicate, argumentPattern[0].get() });
			RangeResult facts = co_await transaction->getRange(KeyRangeRef(prefix, strinc(prefix)), 10000);
			for (KeyValueRef const& fact : facts)
				solutions.push_back({ argumentPattern[0].get(), decodeTrailingElement(fact.key, prefix) });
		} else if (secondBound) {
			Key prefix = encodeTuple({ "edbr"_sr, predicate, argumentPattern[1].get() });
			RangeResult facts = co_await transaction->getRange(KeyRangeRef(prefix, strinc(prefix)), 10000);
			for (KeyValueRef const& fact : facts)
				solutions.push_back({ decodeTrailingElement(fact.key, prefix), argumentPattern[1].get() });
		}
	}
	co_return;
}

// Solve the rule body from `literalIndex` under `bindings`; on completion snapshot the head as a solution.
static Future<Void> continueBody(Transaction* transaction,
                                 Rule rule,
                                 int literalIndex,
                                 Bindings bindings,
                                 std::vector<std::vector<Value>>& solutions,
                                 int* fuelRemaining,
                                 int depth) {
	if (*fuelRemaining <= 0)
		co_return;
	if (literalIndex == (int)rule.body.size()) {
		std::vector<Value> solution;
		for (Term const& headArgument : rule.head.arguments) {
			Optional<Value> resolved = resolveTerm(headArgument, bindings);
			solution.push_back(resolved.present() ? resolved.get() : Value(StringRef()));
		}
		solutions.push_back(std::move(solution));
		co_return;
	}
	Literal const& literal = rule.body[literalIndex];

	// Builtin: extensionOf(Path, Extension) — Path must be bound; bind Extension, continue.
	if (literal.predicate == "ext_of" && literal.arguments.size() == 2) {
		Optional<Value> path = resolveTerm(literal.arguments[0], bindings);
		if (!path.present())
			co_return;
		Value extension = extensionOf(path.get());
		Term const& output = literal.arguments[1];
		if (output.isVariable) {
			Optional<Value> saved = bindings[output.variableIndex];
			bindings[output.variableIndex] = extension;
			co_await continueBody(transaction, rule, literalIndex + 1, bindings, solutions, fuelRemaining, depth);
			bindings[output.variableIndex] = saved;
		} else if (output.constant == extension) {
			co_await continueBody(transaction, rule, literalIndex + 1, bindings, solutions, fuelRemaining, depth);
		}
		co_return;
	}

	// Relation literal: build a sub-pattern from the resolved arguments, solve it, bind outputs, continue.
	std::vector<Optional<Value>> subPattern;
	for (Term const& argument : literal.arguments)
		subPattern.push_back(resolveTerm(argument, bindings));
	std::vector<std::vector<Value>> subSolutions;
	co_await evaluateGoal(
	    transaction, StringRef(literal.predicate), subPattern, subSolutions, fuelRemaining, depth - 1);
	for (std::vector<Value> const& subSolution : subSolutions) {
		if (subSolution.size() != literal.arguments.size())
			continue;
		Bindings extended = bindings;
		bool unified = true;
		for (int argument = 0; argument < (int)literal.arguments.size() && unified; argument++) {
			Term const& term = literal.arguments[argument];
			if (term.isVariable) {
				if (extended[term.variableIndex].present() &&
				    extended[term.variableIndex].get() != subSolution[argument])
					unified = false;
				else
					extended[term.variableIndex] = subSolution[argument];
			} else if (term.constant != subSolution[argument]) {
				unified = false;
			}
		}
		if (unified)
			co_await continueBody(transaction, rule, literalIndex + 1, extended, solutions, fuelRemaining, depth);
	}
	co_return;
}
