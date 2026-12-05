/* The gate's planted control. An archive built from this file holds netphys::plantedSymbol(), and
 * check_no_hidama_symbols.sh must report it, or the gate's pass over .#fdbserver-lib proves nothing. */
namespace netphys {

int plantedSymbol() {
	return 1;
}

} // namespace netphys
