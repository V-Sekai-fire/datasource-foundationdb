// StoreCorpusText.h -- reads and writes the text of the store v1 corpora (store-tuple-v1.txt,
// store-rows-v1.txt), so every differential over them parses one syntax.
#ifndef FDBSERVER_NETPHYS_TOOLS_STORECORPUSTEXT_H
#define FDBSERVER_NETPHYS_TOOLS_STORECORPUSTEXT_H
#pragma once

#include "fdbserver/netphys/StoreTuple.h"

#include <string>
#include <vector>

namespace netphys {
namespace store {
namespace corpus {

inline std::vector<std::string> splitTabs(const std::string& p_line) {
	std::vector<std::string> fields;
	size_t start = 0;
	while (true) {
		size_t tab = p_line.find('\t', start);
		if (tab == std::string::npos) {
			fields.push_back(p_line.substr(start));
			return fields;
		}
		fields.push_back(p_line.substr(start, tab - start));
		start = tab + 1;
	}
}

inline int hexValue(char p_character) {
	if (p_character >= '0' && p_character <= '9') {
		return p_character - '0';
	}
	if (p_character >= 'a' && p_character <= 'f') {
		return p_character - 'a' + 10;
	}
	if (p_character >= 'A' && p_character <= 'F') {
		return p_character - 'A' + 10;
	}
	return -1;
}

inline bool hexToBytes(const std::string& p_hex, std::vector<uint8_t>& p_out) {
	if (p_hex.size() % 2 != 0) {
		return false;
	}
	for (size_t index = 0; index < p_hex.size(); index += 2) {
		int high = hexValue(p_hex[index]);
		int low = hexValue(p_hex[index + 1]);
		if (high < 0 || low < 0) {
			return false;
		}
		p_out.push_back((uint8_t)((high << 4) | low));
	}
	return true;
}

// The corpus writes integers as decimals of up to twenty digits plus a sign, so the full +/-(2^64)
// span -- including the refused edge -- must land in the 128-bit value, never in a 64-bit strtoll.
inline bool parseDecimal(const std::string& p_text, StoreInteger& p_out) {
	if (p_text.empty()) {
		return false;
	}
	size_t index = 0;
	bool negative = p_text[0] == '-';
	if (negative) {
		index = 1;
	}
	if (index >= p_text.size()) {
		return false;
	}
	StoreInteger value = 0;
	for (; index < p_text.size(); index++) {
		if (p_text[index] < '0' || p_text[index] > '9') {
			return false;
		}
		value = value * 10 + (p_text[index] - '0');
	}
	p_out = negative ? -value : value;
	return true;
}

// A tuple is "(element ...)"; a nested tuple is itself an element, so this parses recursively.
inline bool parseTupleText(const std::string& p_text, size_t& p_pos, std::vector<Element>& p_out);

inline bool parseElementText(const std::string& p_text, size_t& p_pos, Element& p_out) {
	if (p_pos >= p_text.size()) {
		return false;
	}
	if (p_text[p_pos] == '(') {
		std::vector<Element> nested;
		if (!parseTupleText(p_text, p_pos, nested)) {
			return false;
		}
		p_out = Element::makeNested(std::move(nested));
		return true;
	}
	size_t start = p_pos;
	while (p_pos < p_text.size() && p_text[p_pos] != ' ' && p_text[p_pos] != ')') {
		p_pos++;
	}
	std::string token = p_text.substr(start, p_pos - start);
	if (token == "false") {
		p_out = Element::makeBoolean(false);
		return true;
	}
	if (token == "true") {
		p_out = Element::makeBoolean(true);
		return true;
	}
	if (token.size() < 2 || token[1] != ':') {
		return false;
	}
	std::string body = token.substr(2);
	switch (token[0]) {
	case 'b': {
		std::vector<uint8_t> bytes;
		if (!hexToBytes(body, bytes)) {
			return false;
		}
		p_out = Element::makeBytes(std::move(bytes));
		return true;
	}
	case 's': {
		std::vector<uint8_t> bytes;
		if (!hexToBytes(body, bytes)) {
			return false;
		}
		p_out = Element::makeString(std::move(bytes));
		return true;
	}
	case 'i': {
		StoreInteger value = 0;
		if (!parseDecimal(body, value)) {
			return false;
		}
		p_out = Element::makeInteger(value);
		return true;
	}
	case 'd': {
		std::vector<uint8_t> bytes;
		if (!hexToBytes(body, bytes) || bytes.size() != 8) {
			return false;
		}
		uint64_t bits = 0;
		for (uint8_t byte : bytes) {
			bits = (bits << 8) | byte;
		}
		p_out = Element::makeDouble(bits);
		return true;
	}
	default:
		return false;
	}
}

inline bool parseTupleText(const std::string& p_text, size_t& p_pos, std::vector<Element>& p_out) {
	if (p_pos >= p_text.size() || p_text[p_pos] != '(') {
		return false;
	}
	p_pos++;
	while (true) {
		if (p_pos >= p_text.size()) {
			return false;
		}
		if (p_text[p_pos] == ')') {
			p_pos++;
			return true;
		}
		Element element;
		if (!parseElementText(p_text, p_pos, element)) {
			return false;
		}
		p_out.push_back(std::move(element));
		if (p_pos < p_text.size() && p_text[p_pos] == ' ') {
			p_pos++;
		}
	}
}

inline bool parseTuple(const std::string& p_text, std::vector<Element>& p_out) {
	size_t pos = 0;
	if (!parseTupleText(p_text, pos, p_out)) {
		return false;
	}
	return pos == p_text.size();
}

inline std::string hexOfBytes(const std::vector<uint8_t>& p_bytes) {
	static const char* digits = "0123456789abcdef";
	std::string text;
	for (uint8_t byte : p_bytes) {
		text.push_back(digits[byte >> 4]);
		text.push_back(digits[byte & 0x0F]);
	}
	return text;
}

inline std::string decimalOf(StoreInteger p_value) {
	bool negative = p_value < 0;
	unsigned __int128 magnitude =
	    negative ? (unsigned __int128)0 - (unsigned __int128)p_value : (unsigned __int128)p_value;
	std::string digits;
	do {
		digits.insert(digits.begin(), (char)('0' + (int)(magnitude % 10)));
		magnitude /= 10;
	} while (magnitude != 0);
	return negative ? "-" + digits : digits;
}

inline std::string tupleText(const std::vector<Element>& p_elements);

inline std::string elementText(const Element& p_element) {
	switch (p_element.family) {
	case TypeFamily::Bytes:
		return "b:" + hexOfBytes(p_element.bytes);
	case TypeFamily::String:
		return "s:" + hexOfBytes(p_element.bytes);
	case TypeFamily::Nested:
		return tupleText(p_element.nested);
	case TypeFamily::Integer:
		return "i:" + decimalOf(p_element.integer);
	case TypeFamily::Double: {
		std::vector<uint8_t> bytes;
		for (int shift = 56; shift >= 0; shift -= 8) {
			bytes.push_back((uint8_t)(p_element.doubleBits >> shift));
		}
		return "d:" + hexOfBytes(bytes);
	}
	case TypeFamily::Boolean:
		return p_element.boolean ? "true" : "false";
	}
	return "";
}

inline std::string tupleText(const std::vector<Element>& p_elements) {
	std::string text = "(";
	for (size_t index = 0; index < p_elements.size(); index++) {
		if (index > 0) {
			text.push_back(' ');
		}
		text += elementText(p_elements[index]);
	}
	return text + ")";
}

} // namespace corpus
} // namespace store
} // namespace netphys

#endif
