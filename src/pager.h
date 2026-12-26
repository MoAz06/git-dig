#pragma once

#include <string>

// Prints this on the terminal. If it does not fit on the screen it goes to the pager that git uses.
void print_in_pager(const std::string& text);
