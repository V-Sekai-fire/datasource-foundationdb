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
static Future<Void> evaluateGoal(Transaction* transaction,
                                 StringRef predicate,
                                 std::vector<Optional<Value>> const& argumentPattern,
                                 std::vector<std::vector<Value>>& solutions,
                                 int* fuelRemaining);
static Future<Void> continueBody(Transaction* transaction,
                                 Rule rule,
                                 int literalIndex,
                                 Bindings bindings,
                                 std::vector<std::vector<Value>>& solutions,
                                 int* fuelRemaining);

// Solve predicate(argumentPattern) over rules + facts. Appends full-argument solution tuples.
Future<Void> RelEngine::query(Transaction* transaction,
                              StringRef predicate,
                              std::vector<Optional<Value>> const& argumentPattern,
                              std::vector<std::vector<Value>>& solutions,
                              int fuel) {
	int fuelRemaining = fuel;
	co_await evaluateGoal(transaction, predicate, argumentPattern, solutions, &fuelRemaining);
}

// Evaluate one goal: expand matching rules, else resolve the functional binary EDB relation.
static Future<Void> evaluateGoal(Transaction* transaction,
                                 StringRef predicate,
                                 std::vector<Optional<Value>> const& argumentPattern,
                                 std::vector<std::vector<Value>>& solutions,
                                 int* fuelRemaining) {
	if (*fuelRemaining <= 0)
		co_return;
	--*fuelRemaining;

	// Load any rules whose head predicate is `predicate`: range over ("rule", predicate, *).
	Key rangeBegin = encodeTuple({ "rule"_sr, predicate });
	RangeResult rules = co_await transaction->getRange(KeyRangeRef(rangeBegin, strinc(rangeBegin)), 1000);

	if (rules.size() > 0) {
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
				co_await continueBody(transaction, rule, 0, bindings, solutions, fuelRemaining);
		}
		co_return;
	}

	// No rules: `predicate` is a functional binary EDB relation ("edb", predicate, arg0) -> arg1.
	if (argumentPattern.size() == 2 && argumentPattern[0].present() && !argumentPattern[1].present()) {
		Optional<Value> stored =
		    co_await transaction->get(encodeTuple({ "edb"_sr, predicate, argumentPattern[0].get() }));
		if (stored.present())
			solutions.push_back({ argumentPattern[0].get(), stored.get() });
	}
	co_return;
}

// Solve the rule body from `literalIndex` under `bindings`; on completion snapshot the head as a solution.
static Future<Void> continueBody(Transaction* transaction,
                                 Rule rule,
                                 int literalIndex,
                                 Bindings bindings,
                                 std::vector<std::vector<Value>>& solutions,
                                 int* fuelRemaining) {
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
			co_await continueBody(transaction, rule, literalIndex + 1, bindings, solutions, fuelRemaining);
			bindings[output.variableIndex] = saved;
		} else if (output.constant == extension) {
			co_await continueBody(transaction, rule, literalIndex + 1, bindings, solutions, fuelRemaining);
		}
		co_return;
	}

	// Relation literal: build a sub-pattern from the resolved arguments, solve it, bind outputs, continue.
	std::vector<Optional<Value>> subPattern;
	for (Term const& argument : literal.arguments)
		subPattern.push_back(resolveTerm(argument, bindings));
	std::vector<std::vector<Value>> subSolutions;
	co_await evaluateGoal(transaction, StringRef(literal.predicate), subPattern, subSolutions, fuelRemaining);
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
			co_await continueBody(transaction, rule, literalIndex + 1, extended, solutions, fuelRemaining);
	}
	co_return;
}
