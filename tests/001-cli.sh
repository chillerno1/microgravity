#!/bin/sh

expect_process "T1.1: help describes every CLI mode" 0 \
    env PATH="$TEST_BIN_DIR:$PATH" microgravity --help <<'STDOUT' 3<<'STDERR'
Usage:
  microgravity login
  microgravity logout
  microgravity models
  microgravity list [--remote]
  microgravity show ID
  microgravity [OPTIONS] resume ID [PROMPT]
  microgravity [OPTIONS] serve [resume ID]
  microgravity [OPTIONS] swarm [PROMPT]
  microgravity mcp-codemode [--cwd DIR] [--add-dir DIR]
  microgravity mcp-swarm --socket PATH --member NAME
  microgravity [OPTIONS]
  microgravity [OPTIONS] PROMPT

Options:
  --model MODEL                  Select the Antigravity model
  --effort EFFORT                Select the thinking level
  --mode MODE                    Select the execution mode
  --codemode MODE                Built-in Code Mode batch MCP (soft, strict, off)
  --no-codemode                  Disable built-in Code Mode (same as --codemode off)
  --swarm                        Enable built-in Swarm coordinator MCP
  --max-workers N                Maximum concurrent swarm workers (1-8, default 4)
  --yolo                         Auto-approve tool permission requests
  --dangerously-skip-permissions Forward --dangerously-skip-permissions to agy acp
  --sandbox                      Run agy acp with terminal sandbox enabled
  --add-dir DIR                  Add an extra workspace directory (repeatable)
  --agent NAME                   Select the Antigravity agent profile
  --auth-method METHOD           ACP auth method (oauth-personal, oauth-business,
                                 gemini-api-key, agent-platform)

Effort values: none, minimal, low, medium, high, xhigh, max
  MICROGRAVITY_EFFORT selects the effort when --effort is absent.
  MICROGRAVITY_CODEMODE selects Code Mode (soft, strict, off; default soft).
STDOUT
STDERR

expect_process "T1.2: --model requires a value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microgravity --model <<'STDOUT' 3<<'STDERR'
Usage:
  microgravity login
  microgravity logout
  microgravity models
  microgravity list [--remote]
  microgravity show ID
  microgravity [OPTIONS] resume ID [PROMPT]
  microgravity [OPTIONS] serve [resume ID]
  microgravity [OPTIONS] swarm [PROMPT]
  microgravity mcp-codemode [--cwd DIR] [--add-dir DIR]
  microgravity mcp-swarm --socket PATH --member NAME
  microgravity [OPTIONS]
  microgravity [OPTIONS] PROMPT

Options:
  --model MODEL                  Select the Antigravity model
  --effort EFFORT                Select the thinking level
  --mode MODE                    Select the execution mode
  --codemode MODE                Built-in Code Mode batch MCP (soft, strict, off)
  --no-codemode                  Disable built-in Code Mode (same as --codemode off)
  --swarm                        Enable built-in Swarm coordinator MCP
  --max-workers N                Maximum concurrent swarm workers (1-8, default 4)
  --yolo                         Auto-approve tool permission requests
  --dangerously-skip-permissions Forward --dangerously-skip-permissions to agy acp
  --sandbox                      Run agy acp with terminal sandbox enabled
  --add-dir DIR                  Add an extra workspace directory (repeatable)
  --agent NAME                   Select the Antigravity agent profile
  --auth-method METHOD           ACP auth method (oauth-personal, oauth-business,
                                 gemini-api-key, agent-platform)

Effort values: none, minimal, low, medium, high, xhigh, max
  MICROGRAVITY_EFFORT selects the effort when --effort is absent.
  MICROGRAVITY_CODEMODE selects Code Mode (soft, strict, off; default soft).
STDOUT
--model requires a model name
STDERR

expect_process "T1.3: --model rejects an option-looking value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microgravity --model --effort high hello <<'STDOUT' 3<<'STDERR'
Usage:
  microgravity login
  microgravity logout
  microgravity models
  microgravity list [--remote]
  microgravity show ID
  microgravity [OPTIONS] resume ID [PROMPT]
  microgravity [OPTIONS] serve [resume ID]
  microgravity [OPTIONS] swarm [PROMPT]
  microgravity mcp-codemode [--cwd DIR] [--add-dir DIR]
  microgravity mcp-swarm --socket PATH --member NAME
  microgravity [OPTIONS]
  microgravity [OPTIONS] PROMPT

Options:
  --model MODEL                  Select the Antigravity model
  --effort EFFORT                Select the thinking level
  --mode MODE                    Select the execution mode
  --codemode MODE                Built-in Code Mode batch MCP (soft, strict, off)
  --no-codemode                  Disable built-in Code Mode (same as --codemode off)
  --swarm                        Enable built-in Swarm coordinator MCP
  --max-workers N                Maximum concurrent swarm workers (1-8, default 4)
  --yolo                         Auto-approve tool permission requests
  --dangerously-skip-permissions Forward --dangerously-skip-permissions to agy acp
  --sandbox                      Run agy acp with terminal sandbox enabled
  --add-dir DIR                  Add an extra workspace directory (repeatable)
  --agent NAME                   Select the Antigravity agent profile
  --auth-method METHOD           ACP auth method (oauth-personal, oauth-business,
                                 gemini-api-key, agent-platform)

Effort values: none, minimal, low, medium, high, xhigh, max
  MICROGRAVITY_EFFORT selects the effort when --effort is absent.
  MICROGRAVITY_CODEMODE selects Code Mode (soft, strict, off; default soft).
STDOUT
--model requires a model name
STDERR

expect_process "T1.4: --effort rejects an unknown value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microgravity --effort turbo <<'STDOUT' 3<<'STDERR'
Usage:
  microgravity login
  microgravity logout
  microgravity models
  microgravity list [--remote]
  microgravity show ID
  microgravity [OPTIONS] resume ID [PROMPT]
  microgravity [OPTIONS] serve [resume ID]
  microgravity [OPTIONS] swarm [PROMPT]
  microgravity mcp-codemode [--cwd DIR] [--add-dir DIR]
  microgravity mcp-swarm --socket PATH --member NAME
  microgravity [OPTIONS]
  microgravity [OPTIONS] PROMPT

Options:
  --model MODEL                  Select the Antigravity model
  --effort EFFORT                Select the thinking level
  --mode MODE                    Select the execution mode
  --codemode MODE                Built-in Code Mode batch MCP (soft, strict, off)
  --no-codemode                  Disable built-in Code Mode (same as --codemode off)
  --swarm                        Enable built-in Swarm coordinator MCP
  --max-workers N                Maximum concurrent swarm workers (1-8, default 4)
  --yolo                         Auto-approve tool permission requests
  --dangerously-skip-permissions Forward --dangerously-skip-permissions to agy acp
  --sandbox                      Run agy acp with terminal sandbox enabled
  --add-dir DIR                  Add an extra workspace directory (repeatable)
  --agent NAME                   Select the Antigravity agent profile
  --auth-method METHOD           ACP auth method (oauth-personal, oauth-business,
                                 gemini-api-key, agent-platform)

Effort values: none, minimal, low, medium, high, xhigh, max
  MICROGRAVITY_EFFORT selects the effort when --effort is absent.
  MICROGRAVITY_CODEMODE selects Code Mode (soft, strict, off; default soft).
STDOUT
--effort: unsupported reasoning effort 'turbo' (expected one of: none, minimal, low, medium, high, xhigh, max)
STDERR

expect_process "T1.5: unauthenticated ACP session suggests login" 1 \
    run_with_mock auth-required env -u GEMINI_API_KEY MICROGRAVITY_HOME="$TEST_WORKDIR/auth-home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity hello <<'STDOUT' 3<<'STDERR'
STDOUT
Agent failed: Not logged in to Antigravity. Run 'microgravity login' (or set GEMINI_API_KEY) first.
STDERR

expect_process "T1.6: logout calls ACP logout" 0 \
    run_with_mock logout env MICROGRAVITY_HOME="$TEST_WORKDIR/logout-home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity logout <<'STDOUT' 3<<'STDERR'
Logged out.
STDOUT
STDERR

expect_process "T1.7: models lists available Antigravity models and efforts" 0 \
    run_with_mock default-prompt env MICROGRAVITY_HOME="$TEST_WORKDIR/models-home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity models <<'STDOUT' 3<<'STDERR'
* gemini-4-neon	Gemini 4 Neon
  gemini-4-carbon	Gemini 4 Carbon
  gemini-4-hydrogen	Gemini 4 Hydrogen

Thinking efforts: low medium* high xhigh max
STDOUT
STDERR

expect_process "T1.8: list --remote queries ACP session/list" 0 \
    run_with_mock remote-list env MICROGRAVITY_HOME="$TEST_WORKDIR/remote-list-home" \
        PATH="$TEST_BIN_DIR:$PATH" microgravity list --remote <<'STDOUT' 3<<'STDERR'
agy-sess-001	2026-12-01T00:00:00Z	/tmp/proj-a	Fix parser
agy-sess-002	2026-12-01T01:00:00Z	/tmp/proj-b	Add tests
STDOUT
STDERR

expect_process "T1.9: --codemode rejects an unknown value" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microgravity --codemode=bogus hello <<'STDOUT' 3<<'STDERR'
Usage:
  microgravity login
  microgravity logout
  microgravity models
  microgravity list [--remote]
  microgravity show ID
  microgravity [OPTIONS] resume ID [PROMPT]
  microgravity [OPTIONS] serve [resume ID]
  microgravity [OPTIONS] swarm [PROMPT]
  microgravity mcp-codemode [--cwd DIR] [--add-dir DIR]
  microgravity mcp-swarm --socket PATH --member NAME
  microgravity [OPTIONS]
  microgravity [OPTIONS] PROMPT

Options:
  --model MODEL                  Select the Antigravity model
  --effort EFFORT                Select the thinking level
  --mode MODE                    Select the execution mode
  --codemode MODE                Built-in Code Mode batch MCP (soft, strict, off)
  --no-codemode                  Disable built-in Code Mode (same as --codemode off)
  --swarm                        Enable built-in Swarm coordinator MCP
  --max-workers N                Maximum concurrent swarm workers (1-8, default 4)
  --yolo                         Auto-approve tool permission requests
  --dangerously-skip-permissions Forward --dangerously-skip-permissions to agy acp
  --sandbox                      Run agy acp with terminal sandbox enabled
  --add-dir DIR                  Add an extra workspace directory (repeatable)
  --agent NAME                   Select the Antigravity agent profile
  --auth-method METHOD           ACP auth method (oauth-personal, oauth-business,
                                 gemini-api-key, agent-platform)

Effort values: none, minimal, low, medium, high, xhigh, max
  MICROGRAVITY_EFFORT selects the effort when --effort is absent.
  MICROGRAVITY_CODEMODE selects Code Mode (soft, strict, off; default soft).
STDOUT
--codemode: unsupported codemode value 'bogus' (expected one of: soft, strict, off)
STDERR

expect_process "T1.10: --max-workers rejects out-of-range values" 1 \
    env PATH="$TEST_BIN_DIR:$PATH" microgravity --max-workers 9 hello <<'STDOUT' 3<<'STDERR'
Usage:
  microgravity login
  microgravity logout
  microgravity models
  microgravity list [--remote]
  microgravity show ID
  microgravity [OPTIONS] resume ID [PROMPT]
  microgravity [OPTIONS] serve [resume ID]
  microgravity [OPTIONS] swarm [PROMPT]
  microgravity mcp-codemode [--cwd DIR] [--add-dir DIR]
  microgravity mcp-swarm --socket PATH --member NAME
  microgravity [OPTIONS]
  microgravity [OPTIONS] PROMPT

Options:
  --model MODEL                  Select the Antigravity model
  --effort EFFORT                Select the thinking level
  --mode MODE                    Select the execution mode
  --codemode MODE                Built-in Code Mode batch MCP (soft, strict, off)
  --no-codemode                  Disable built-in Code Mode (same as --codemode off)
  --swarm                        Enable built-in Swarm coordinator MCP
  --max-workers N                Maximum concurrent swarm workers (1-8, default 4)
  --yolo                         Auto-approve tool permission requests
  --dangerously-skip-permissions Forward --dangerously-skip-permissions to agy acp
  --sandbox                      Run agy acp with terminal sandbox enabled
  --add-dir DIR                  Add an extra workspace directory (repeatable)
  --agent NAME                   Select the Antigravity agent profile
  --auth-method METHOD           ACP auth method (oauth-personal, oauth-business,
                                 gemini-api-key, agent-platform)

Effort values: none, minimal, low, medium, high, xhigh, max
  MICROGRAVITY_EFFORT selects the effort when --effort is absent.
  MICROGRAVITY_CODEMODE selects Code Mode (soft, strict, off; default soft).
STDOUT
--max-workers must be an integer between 1 and 8
STDERR
