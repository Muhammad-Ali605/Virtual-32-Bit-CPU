# Virtual 32-bit CPU & RAY-OS

A virtual 32-bit CPU with a two-pass assembler, memory/register visualizer, 32x32 pixel display, terminal output, and **RAY-OS** mode built in C++ with **raylib**.

## Architecture Overview

- **Instruction Format (32-bit):**
  - `bits 31–24`: Opcode (8 bits)
  - `bits 23–16`: Register (`R0`–`R15`, 8 bits; `R15` serves as stack pointer)
  - `bits 15–0`: Operand (16 bits — immediate value, memory address, jump target, or second register)
- **Memory Map (`MEM_SIZE = 8192`):**
  - `0–2047`: Program/OS region
  - `2048–4095` (`APP_BASE`): Loaded user apps region
  - `4096+` (`SCREEN_START`): `32x32` display buffer
  - Special I/O memory addresses (`193`–`199`):
    - `193`: Current minute
    - `194`: Network fetch trigger / status (`handleFetch`)
    - `195`: Disk load trigger / status (`handleDiskLoad`)
    - `196`: Current hour
    - `197`: Elapsed milliseconds (`GetTime() * 1000.0`)
    - `198`: Random 16-bit value
    - `199`: Key input code

## Supported Instructions

- **Data & Memory:** `LOADI`, `LOAD`, `STORE`, `MOV`, `STOREP`, `LOADP`, `PUSH`, `POP`
- **Arithmetic & Logic:** `ADD`, `SUB`, `MUL`, `DIV`, `MOD`, `INC`, `DEC`, `CMP`
- **Control Flow:** `JMP`, `JZ`, `JNZ`, `JL`, `JG`, `CALL`, `RET`, `HALT`
- **Display & I/O:** `PRINT`, `PRINTC`, `PUTC`, `VSYNC`

## Assembly Programs & Files

Place these program files in the working directory alongside the executable:

- `fib.txt` — Fibonacci sequence program
- `countdown.txt` — Countdown program
- `snake.txt` — Snake program
- `anim.txt` — Animation program
- `os.txt` — **RAY-OS** mode
- `walk.txt` — Optional app loaded via disk I/O (`appId = 2`)

## Controls

- `SPACE` — Execute one instruction step
- `A` — Toggle auto-run
- `T` — Toggle turbo mode
- `UP` / `DOWN` — Adjust execution speed
- `R` — Reset and reload the current program
- `M` — Return to the main tile menu
- `1`–`4`, `ESC`, `I`, `J`, `K`, `L` — Send key input codes to memory address `199`

## Building & Running

1. Open the project in **Visual Studio** (or build with your C++ compiler) with **raylib** linked.
2. Ensure `curl` is available in your system `PATH` if using `handleFetch` (address `194`).
3. Build and run from the project folder so relative `.txt` program files are found.