/*
  Ethereal is a UCI chess playing engine authored by Andrew Grant.
  <https://github.com/AndyGrant/Ethereal>     <andrew@grantnet.us>

  Ethereal is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Ethereal is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#pragma once

#include <stdbool.h>
#include <stddef.h>

/// Minimal wrapper to run other programs, optionally with a pipe to talk to them. All
/// child processes are killed by the Operating System if we exit for any reason

typedef struct Process Process;

bool process_self_path(char *buffer, size_t size);
Process* process_spawn(char *const argv[], bool pipes);
bool process_write(Process *process, const char *text);
bool process_read_line(Process *process, char *buffer, size_t size, int timeout_ms);
int process_wait(Process *process);
void process_kill(Process *process);
