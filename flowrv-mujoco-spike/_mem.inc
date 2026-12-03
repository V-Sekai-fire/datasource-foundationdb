	// little-endian field readers over a raw ELF byte buffer
	static uint64_t rd64(const std::vector<uint8_t>& b, size_t o) {
		uint64_t v = 0;
		for (int i = 0; i < 8; i++)
			v |= (uint64_t)b[o + i] << (8 * i);
		return v;
	}
	static uint16_t rd16(const std::vector<uint8_t>& b, size_t o) { return b[o] | (b[o + 1] << 8); }

	// Parse an ELF64 and map its PT_LOAD segments into a flat arena [memBase, memBase+size); set entry.
	bool loadElf(const std::string& path) {
		std::ifstream f(path, std::ios::binary);
		if (!f)
			return false;
		std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		if (b.size() < 64 || b[0] != 0x7f || b[1] != 'E' || b[2] != 'L' || b[3] != 'F' || b[4] != 2 /*ELF64*/)
			return false;
		entry = rd64(b, 24);
		uint64_t phoff = rd64(b, 32);
		uint16_t phentsize = rd16(b, 54), phnum = rd16(b, 56);
		uint64_t lo = UINT64_MAX, hi = 0;
		for (uint16_t i = 0; i < phnum; i++) {
			size_t ph = phoff + (size_t)i * phentsize;
			if (ph + 56 > b.size())
				return false;
			if ((rd64(b, ph) & 0xffffffffu) != 1 /*PT_LOAD*/)
				continue; // p_type is the low 4 bytes (p_flags the high)
			uint64_t vaddr = rd64(b, ph + 16), memsz = rd64(b, ph + 40);
			lo = std::min(lo, vaddr);
			hi = std::max(hi, vaddr + memsz);
		}
		if (lo == UINT64_MAX || hi <= lo)
			return false;
		memBase = lo & ~uint64_t(0xfff); // page-align the base down
		mem.assign((size_t)(hi - memBase) + STACK_BYTES, 0);
		for (uint16_t i = 0; i < phnum; i++) {
			size_t ph = phoff + (size_t)i * phentsize;
			if ((rd64(b, ph) & 0xffffffffu) != 1)
				continue;
			uint64_t off = rd64(b, ph + 8), vaddr = rd64(b, ph + 16), filesz = rd64(b, ph + 32);
			if (off + filesz > b.size() || (vaddr - memBase) + filesz > mem.size())
				return false;
			std::copy(b.begin() + off, b.begin() + off + filesz, mem.begin() + (vaddr - memBase));
		}
		return true;
	}

	bool inArena(uint64_t addr, uint64_t width) const {
		return addr >= memBase && (addr - memBase) + width <= mem.size();
	}
	uint32_t fetch(uint64_t a) const {
		if (!inArena(a, 4))
			return 0;
		uint64_t o = a - memBase;
		return mem[o] | (mem[o + 1] << 8) | (mem[o + 2] << 16) | (uint32_t(mem[o + 3]) << 24);
	}
	uint64_t memRead(uint64_t a, int bytes) const {
		uint64_t o = a - memBase, v = 0;
		for (int i = 0; i < bytes; i++)
			v |= (uint64_t)mem[o + i] << (8 * i);
		return v;
	}
	void memWrite(uint64_t a, int bytes, uint64_t v) {
		uint64_t o = a - memBase;
		for (int i = 0; i < bytes; i++)
			mem[o + i] = (uint8_t)(v >> (8 * i));
	}
