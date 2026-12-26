// Subcommands of the `graupel` command-line tool.
#pragma once

#include "tools/args.h"

namespace graupel {

int cmd_load(const Args& args);
int cmd_info(const Args& args);
int cmd_query(const Args& args);
int cmd_bench(const Args& args);
int cmd_fuzz(const Args& args);
int cmd_membw(const Args& args);

}  // namespace graupel
