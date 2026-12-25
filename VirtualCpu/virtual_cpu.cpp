// ============================================================
// Virtual 32-bit CPU with a small assembler
//
// Instruction format (32 bits):
//   bits 31-24 : opcode   (8 bits)
//   bits 23-16  : register (8 bits)
//   bits 15-0   : operand  (16 bits: a value, a memory address,
//                          a jump target, or a register number)
// Flow: text program -> assembler -> memory[] -> CPU loop -> output
// ============================================================
#include <iostream>
#include "raylib.h"
#include<string>
#include<sstream>
#include<cctype> // for isdigit()
#include<fstream>//for file handling
#include<cstdlib>
#include<ctime>
#include<cmath>
using namespace std;
const int TILES = 6;
struct tile {
    const char* text;//text shown on tile
    const char* filename;//file name which it loads
    Color color;//light color
    Color color2;//dark color
    Rectangle r;
};
tile t[TILES] = {
    { "Fibonacci", "fib.txt",  Color{ 255,150,100,255 }, Color{ 255,70,30,255 },{ 290,120,300,140 } },
    { "Countdown", "countdown.txt", Color{ 120,160,255,255 }, Color{ 70,70,255,255 },{ 610,120,300,300 } },
    { "Snake game",      "snake.txt",      Color{ 140,255,200,255 }, Color{ 0,190,120,255 },{ 290,280,140,140 } },
    { "Animation", "anim.txt",  Color{ 255,220,100,255 }, Color{ 230,140,0,255 },{ 450,280,140,140 } },
    { "RAY-OS",    "os.txt",        Color{ 56,189,248,255 },  Color{ 30,64,175,255 },{ 290,440,300,120 } },
    { "Sorting", "sort.txt", Color{ 255,120,160,255 }, Color{ 200,30,110,255 },{ 610,440,300,120 } }
};
Sound sfxClick, sfxBlip, sfxError, sfxChime, sfxHalt, sfxType;
bool soundOn = true;
string currentFile;
bool autoRun = false;   // is the CPU running by itself?
int speed = 24;         // frames to wait between steps (smaller = faster)
int frameCount = 0;     // frames since the last step
// Global on purpose: collectLabel fills it, findLabel reads it,
// so both functions must be able to see the same arrays.
const int REG_SIZE = 16;
const int MAX_LABELS = 50;
const int SCREEN_START = 4096;
const int SCREEN_W = 128;
const int APP_BASE = 2048;     // where loaded user apps live
const int MEM_SIZE = 32768; 
const int TERM_LINES = 10;
string termBuf[TERM_LINES];
int termRow = 0;
bool flagZero = false, flagLess = false, flagGreater = false;
bool vsyncWait = false;
bool vsyncMode = false; // auto-enables 60fps mode when a program uses VSYNC
string labelNames[MAX_LABELS];//store label names
int labelSlot[MAX_LABELS] = { 0 };//store slots
int labelcount = 0;//how many labels have been stored so far
unsigned int memory[MEM_SIZE] = { 0 }; //1024 words of 32 bits: holds program and data 
unsigned int regs[REG_SIZE] = { 0 }; //Registers R0-R15
unsigned int prevRegs[REG_SIZE] = { 0 };//it holds previous values of registers(Before changing in program)
int pc = 0; //program counter=slot of next instruction in memory
bool running = true;
// Program as text. Labels end with ':' and are used by name in jumps
string program[MEM_SIZE];
bool inMenu = true;
Texture2D screenTex;
unsigned short pixels[SCREEN_W * SCREEN_W];     // one RGB565 value per screen cell
Color palette[10] = { Color{ 28,30,42,255 }, LIME, RED, GOLD, SKYBLUE, PURPLE,
                      ORANGE, WHITE, Color{ 25,45,95,255 }, Color{ 244,63,94,255 } };
unsigned short pal565[10];
unsigned short toRGB565(Color c) {
    return ((c.r >> 3) << 11) | ((c.g >> 2) << 5) | (c.b >> 3);
}
//----------Function prototypes---------------
//// look up a label name in the table; returns its slot, or -1 if not found
int findLabel(string);
//split instruction into mnemonic,register and operand
void splitLine(string, string&, string&, string&);
//convert mnemonic to opcode
int getOpcode(string);
//convert reg(e.g R1) to its register number(e.g 1)
int regNumber(string);
//join all parts to form a instruction
unsigned int assembleLine(string);
//it's void and stores labels in the global arrays, so it doesn't return anything.
void collectLabel(string[], int,int);
//load program from a file
int loadProgram(string, string[], int);
//CPU runs one instruction at a time
void step();
//set pc to 0,running to true and clear regs[] and memory[]
void resetCPU();
//it loads file, collect labels and runs assembleLine to assemble each line 
//and store 32 bit result in memory[i]
bool loadAndAssemble(string,int baseAddr=0);
//checks if operand is valid
bool isNumber(string);
//draw registers
void drawRegisters();
//shows status like cpu status and program counter
void drawStatus();
//make tiles(buttons on screen)
void drawTile();
//make memory grid
void drawMemory();
//for auto running
void updateAutoRun();
//for program listing
void drawProgramListing();
//for drawing screen
void drawScreen();
//for fetching data from internet
void handleFetch(unsigned int siteId);
//for making sound
Sound makeTone(float f1, float f2, float secs, float vol);
void sfx(Sound s) { if (soundOn) PlaySound(s); }
//Terminal functions:
void termClear();
void termChar(char ch);
void termPrintNum(unsigned int v);
void drawTerminal();
void handleDiskLoad(unsigned int appId);//choose file based on id in memory[195]
//---------Opcodes-------------
const int HALT = 0;  //stop program
const int LOADI = 1; //LOADI R,value (stores operand value in R)
const int LOAD = 2;  //LOAD R,addr (copies memory[addr] into R)
const int ADD = 3;   //ADD R,R2 it gives R=R+R2
const int PRINT = 4; //PRINT R :show R on screen
const int STORE = 5; //STORE R,addr (it copies register into memory. memory[addr]=register)
const int SUB = 6; //SUB R,R2 :R=R-R2
const int JMP = 7; //JMP addr :it jumps to addr
const int JZ = 8; //JZ R,addr :JMP to addr if R is 0
const int MUL = 9;//MUL R1,R2 :R1=R1*R2
const int JNZ = 10;//JNZ R1,addr :jumps to addr if R is not 0
const int MOV = 11;//MOV R1,R2 :copies R2 in R1
const int INC = 12;//INC R1: add 1 to R1
const int DEC = 13;//DEC R1: subtract 1 from R1
const int STOREP = 14;//Store R1 at memory address held in R2
const int LOADP = 15;//LOADP R1,R2: Load value from memory address held at R2 into R1
const int CMP = 16; // CMP R1, R2
const int JL = 17; // JL label  (if R1 < R2)
const int JG = 18; // JG label  (if R1 > R2)
const int DIV = 19; // DIV R1, R2
const int MOD = 20; // MOD R1, R2
const int PUSH = 21; // PUSH R1
const int POP = 22; // POP R1
const int CALL = 23; // CALL label(also saves pc of that instruction)
const int RET = 24; // RET (to roll back to that instruction saved by CALL)
const int VSYNC = 25; // VSYNC (wait for next frame)
const int PRINTC = 26; // PRINTC R1  (print ASCII char in R1)
const int PUTC = 27; // PUTC 'A'   (print literal char or 10=newline, 12=clear)
int main()
{
    srand(time(0));
    InitWindow(1200, 700, "Virtual 32-bit CPU");
    for (int i = 0; i < 10; i++) pal565[i] = toRGB565(palette[i]);
    Image img = GenImageColor(SCREEN_W, SCREEN_W, BLACK);
    ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R5G6B5);
    screenTex = LoadTextureFromImage(img);
    UnloadImage(img);
    SetTextureFilter(screenTex, TEXTURE_FILTER_POINT);
    InitAudioDevice();
    sfxClick = makeTone(900, 600, 0.03f, 0.5f);
    sfxBlip = makeTone(600, 900, 0.08f, 0.5f);
    sfxError = makeTone(220, 120, 0.25f, 0.6f);
    sfxChime = makeTone(880, 1320, 0.30f, 0.5f);
    sfxHalt = makeTone(600, 150, 0.50f, 0.5f);
    sfxType = makeTone(1200, 1200, 0.015f, 0.15f);
    SetTargetFPS(60);
    SetExitKey(KEY_NULL);
    while (!WindowShouldClose()) {
        BeginDrawing();
        if (IsKeyPressed(KEY_N)) soundOn = !soundOn;
        if (inMenu) {
            ClearBackground(BLACK);
            DrawRectangleGradientV(0, 0, GetScreenWidth(), GetScreenHeight(),
                Color{ 100, 10, 115, 255 },
                Color{ 20, 10, 50, 255 });
            drawTile();
            for (int i = 0; i < TILES; i++) {
                if (CheckCollisionPointRec(GetMousePosition(), t[i].r) && IsMouseButtonPressed(MOUSE_LEFT_BUTTON)) {
                    resetCPU();
                    string f = t[i].filename;
                    int base = (f == "os.txt" || f == "anim.txt") ? 200 : 0;
                    if (loadAndAssemble(t[i].filename, base)) {
                        sfx(sfxBlip);
                        inMenu = false;
                        currentFile = t[i].filename;
                        pc = base;
                    }
                    else sfx(sfxError);
                }
            }
        }
        else {
            ClearBackground(Color{ 24, 26, 38, 255 });
            if (currentFile == "os.txt") {
                DrawText(TextFormat("STATUS: %s   |   SPEED: %s   |   T = TURBO   R = REBOOT   M = MENU   ESC = EXIT APP",
                    (running ? "RUNNING" : "HALTED"),
                    (speed == 1 ? "TURBO" : "SLOW")),
                    36, 658, 18, LIGHTGRAY);
            }
            else {
                drawRegisters();
                drawMemory();
                drawStatus();
                drawProgramListing();
            }
            updateAutoRun();
            drawScreen();
            drawTerminal();
            if (IsKeyPressed(KEY_ONE))    memory[199] = 10;
            if (IsKeyPressed(KEY_TWO))    memory[199] = 11;
            if (IsKeyPressed(KEY_THREE))  memory[199] = 12;
            if (IsKeyPressed(KEY_FOUR))   memory[199] = 13;
            if (IsKeyPressed(KEY_ESCAPE)) memory[199] = 27;
            if (IsKeyPressed(KEY_ONE) || IsKeyPressed(KEY_TWO) || IsKeyPressed(KEY_THREE) ||
                IsKeyPressed(KEY_FOUR)) sfx(sfxBlip);
            memory[198] = rand() % 65536;
            memory[197] = (unsigned int)(GetTime() * 1000.0);
            time_t now = time(0);
            tm lt;
            localtime_s(&lt, &now);
            memory[196] = lt.tm_hour;
            memory[193] = lt.tm_min;
            if (IsKeyDown(KEY_I)) memory[199] = 1;
            if (IsKeyDown(KEY_J)) memory[199] = 2;
            if (IsKeyDown(KEY_K)) memory[199] = 3;
            if (IsKeyDown(KEY_L)) memory[199] = 4;
            if (IsKeyPressed(KEY_SPACE)) {
                step();        // one instruction per Space press
                sfx(sfxClick);
            }
            if (IsKeyPressed(KEY_R)) {
                resetCPU();//pressing R resets CPU
                int base = (currentFile == "os.txt" || currentFile == "anim.txt") ? 200 : 0;
                loadAndAssemble(currentFile,base);
                autoRun = false;
                frameCount = 0;
                pc = base;
            }
            if (IsKeyPressed(KEY_M)) {
                inMenu = true;//Pressing M returns to menu
            }
        }
        EndDrawing();
    }
    UnloadTexture(screenTex);
    CloseAudioDevice();
    CloseWindow();
    return 0;
}
//Splits one instruction into three parts(labels are removed by assembleLine)
void splitLine(string line, string& a, string& b, string& c) {
    //turn commas in space 
    for (int i = 0; i < line.length(); i++) {
        if (line[i] == ',') {
            line[i] = ' ';
        }
    }
    //stringstream sperates on basis of spaces
    //it also skips leading space
    //if there is no c or b it is left empty
    stringstream ss(line);
    ss >> a;
    ss >> b;
    ss >> c;
}
//gives opcode for mnrmonic and returns -1 for unknown one
int getOpcode(string mnemonic) {
    if (mnemonic == "HALT")return HALT;
    if (mnemonic == "LOADI")return LOADI;
    if (mnemonic == "LOAD")return LOAD;
    if (mnemonic == "ADD")return ADD;
    if (mnemonic == "PRINT")return PRINT;
    if (mnemonic == "STORE")return STORE;
    if (mnemonic == "SUB")return SUB;
    if (mnemonic == "JMP")return JMP;
    if (mnemonic == "JZ")return JZ;
    if (mnemonic == "MUL")return MUL;
    if (mnemonic == "JNZ")return JNZ;
    if (mnemonic == "MOV")return MOV;
    if (mnemonic == "INC")return INC;
    if (mnemonic == "DEC")return DEC;
    if (mnemonic == "STOREP") return STOREP;
    if (mnemonic == "LOADP")  return LOADP;
    if (mnemonic == "CMP")    return CMP;
    if (mnemonic == "JL")     return JL;
    if (mnemonic == "JG")     return JG;
    if (mnemonic == "DIV")    return DIV;
    if (mnemonic == "MOD")    return MOD;
    if (mnemonic == "PUSH")   return PUSH;
    if (mnemonic == "POP")    return POP;
    if (mnemonic == "CALL")   return CALL;
    if (mnemonic == "RET")    return RET;
    if (mnemonic == "VSYNC")  return VSYNC;
    if (mnemonic == "PRINTC") return PRINTC;
    if (mnemonic == "PUTC")   return PUTC;
    else return-1;
}
//turns "R3" in 3 and returns -1 it is not between R0-R15
int regNumber(string y) {
    if (y.length() < 2 || y.length() > 3 || y[0] != 'R')return -1;
    for (int i = 1; i < y.length(); i++) {
        if (!isdigit(y[i])) {
            return -1;
        }
    }
    int n = stoi(y.substr(1));
    if (n >= REG_SIZE)return -1;
    return n;

}
// Pass 2: turns one line of text into a 32-bit instruction.
unsigned int assembleLine(string line) {
    string x, y, z;
    //strips away label name. it identifies it if it ends with :
    //so only instruction is left for splitling
    size_t sp = line.find(' ');
    size_t pos = line.find(':');
    if (pos != string::npos && (sp == string::npos || pos < sp)) {
        line = line.substr(pos + 1);
    }
    splitLine(line, x, y, z);
    int opcode = getOpcode(x);
    int reg = 0;
    int operand = 0;
    switch (opcode) {
    case HALT:case RET: break; //HALT
    case VSYNC: vsyncMode = true; break;
    case LOADI: case LOAD: case STORE: reg = regNumber(y);    // register + number
        if (!isNumber(z)) {
            cout << "Bad number at a line " << line << endl;
            return 0;
        }
        operand = stoi(z); break;
    case ADD:case SUB:case MUL:case MOV:case STOREP:case LOADP:case MOD:case DIV:case CMP:
        reg = regNumber(y); // register + register
        operand = regNumber(z); break;
    case PRINT:case INC:case DEC:case PUSH: case POP:case PRINTC:
        reg = regNumber(y); break; // register only
    case JMP:case JL: case JG: case CALL:   //if it starts with digit then operand is a plain 
        if (isdigit(y[0])) {               //otherwise find labelslot by findlabel
            if (!isNumber(y)) {
                cout << "Bad number at a line " << line << endl;
                return 0;
            }
            operand = stoi(y);
        }
        else operand = findLabel(y);
        break;
    case JZ:case JNZ: {
        reg = regNumber(y);      //register and label or register as operand
        if (isdigit(z[0])) {
            if (!isNumber(z)) {
                cout << "Bad number at a line " << line << endl;
                return 0;
            }
            operand = stoi(z);
        }
        else operand = findLabel(z);
        break;
    }
    case PUTC: {
        size_t q = line.find('\'');
        if (q != string::npos && q + 2 < line.length() && line[q + 2] == '\'') {
            operand = (unsigned char)line[q + 1];
        }
        else if (isNumber(y)) {
            operand = stoi(y);
        }
        else {
            cout << "Bad char in PUTC: " << line << endl;
            return 0;
        }
        break;
    }
    default: cout << "Unknown instruction: " << x << endl;
        return 0; //0 is Halt so bad line stops program
    }
    if (operand < 0) {
        cout << "Unknown label in line " << line << endl;
        return 0;
    }
    if (reg == -1) {
        cout << "Bad register in line " << line << endl;
        return 0;
    }
    if (operand > 0xFFFF) {
        cout << "Operand too big in line " << line << endl;
        return 0;
    }
    //in case some instructions try to read out of memory array.
    if ((opcode == LOAD || opcode == STORE || opcode == JMP || opcode == JZ ||
        opcode == JNZ || opcode == JL || opcode == JG || opcode == CALL)
        && operand >= MEM_SIZE){
        cout << "Address out of range in line " << line << endl;
        return 0;
    }
    // Pack the three fields into one 32-bit number
    return (opcode << 24) | (reg << 16) | operand;
}
//if first word ends with ':',it is a label
//and it store its name(without the colon) and the slot (line number)
void collectLabel(string program[], int count,int baseAddr) {
    for (int i = 0; i < count; i++) {
        stringstream ss(program[i]);
        string label;
        ss >> label;
        if (!label.empty() && label[label.length() - 1] == ':') {
            string name = label.substr(0, label.length() - 1);    // "loop:" -> "loop"
            if (labelcount >= MAX_LABELS) {
                cout << "Too many labels \n";
                return;
            }
            if (findLabel(name) == -1) {
                labelNames[labelcount] = name;
                labelSlot[labelcount] = baseAddr+i;
                labelcount++;
            }
            else {
                return;
            }
        }
    }
}
//looks a label which was operand and returns its slot number. if doesnt exist
//returns -1
int findLabel(string name) {
    for (int i = 0; i < labelcount; i++) {
        if (labelNames[i] == name) {
            return labelSlot[i];
        }
    }
    return -1;
}
int loadProgram(string filename, string program[], int maxlines) {
    ifstream file(filename);
    if (!file.is_open()) return -1;
    int count = 0;
    string line, pendingLabel = "";
    while (count < maxlines && getline(file, line)) {
        size_t c = line.find("//");
        if (c != string::npos) line = line.substr(0, c);
        c = line.find(';');
        if (c != string::npos) line = line.substr(0, c);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        size_t first = line.find_first_not_of(" \t");
        if (first == string::npos) continue;
        line = line.substr(first);

        if (line.back() == ':' && line.find(' ') == string::npos) {
            pendingLabel = line;
            continue;
        }
        if (!pendingLabel.empty()) {
            line = pendingLabel + " " + line;
            pendingLabel = "";
        }
        program[count++] = line;
    }
    return count;
}
void termClear() {
    for (int i = 0; i < TERM_LINES; i++) termBuf[i] = "";
    termRow = 0;
}

void termNewLine() {
    if (termRow < TERM_LINES - 1) {
        termRow++;
    }
    else {
        for (int i = 0; i < TERM_LINES - 1; i++) termBuf[i] = termBuf[i + 1];
        termBuf[TERM_LINES - 1] = "";
    }
}

void termChar(char ch) {
    if (ch == 12) { termClear(); return; }       // 12 = clear terminal
    if (ch == '\n' || ch == 10) { termNewLine(); return; }
    if (ch >= 32 && ch <= 126) {
        static double lastType = 0;
        if (GetTime() - lastType > 0.05) { sfx(sfxType); lastType = GetTime(); }
        if (termBuf[termRow].length() >= 34) termNewLine();
        termBuf[termRow] += ch;
    }
}

void termPrintNum(unsigned int v) {
    string s = to_string(v);
    for (char c : s) termChar(c);
}

void drawTerminal() {
    bool osMode = (currentFile == "os.txt");
    int x0 = osMode ? 640 : 825;
    int y0 = osMode ? 56 : 426;
    int w = osMode ? 520 : 352;
    int h = osMode ? 576 : 250;
    int fsz = osMode ? 24 : 18;
    int stepY = osMode ? 48 : 23;

    DrawText(osMode ? "RAY-OS TERMINAL" : "Terminal:", x0, osMode ? 22 : y0 - 22, osMode ? 22 : 20, osMode ? SKYBLUE : LIGHTGRAY);
    DrawRectangle(x0, y0, w, h, Color{ 14, 16, 24, 255 });
    DrawRectangleLines(x0, y0, w, h, Color{ 60, 75, 105, 255 });
    for (int i = 0; i < TERM_LINES; i++) {
        DrawText(termBuf[i].c_str(), x0 + 16, y0 + 18 + i * stepY, fsz, LIME);
    }
}
void step() {
    if (!running || pc >= MEM_SIZE) {
        running = false; return;
    }
    for (int i = 0; i < REG_SIZE; i++) {
        prevRegs[i] = regs[i];
    }
    unsigned int ins = memory[pc];    //fetch instruction
    pc++;   //move pc on
    int opcode = ins >> 24;     //decode : top 8 its
    int reg = ins >> 16 & 0xFF;   //decode middle 8 bits for registers
    int operand = ins & 0xFFFF;   //decode bottom 16 bits for operand
    switch (opcode) {
    case HALT:running = false; sfx(sfxHalt); break;
    case LOADI:regs[reg] = operand; break;   // operand is the value itself
    case LOAD:regs[reg] = memory[operand]; break;    //operand is address
    case ADD:regs[reg] = regs[operand] + regs[reg]; break;   //operand is register number because 
        //ADD R1,R2 R1=R1+R2
    case PRINT:  termPrintNum(regs[reg]); break;
    case SUB:regs[reg] = regs[reg] - regs[operand]; break;
    case JMP:pc = operand; break;
    case JZ:if (regs[reg] == 0)pc = operand; break;   //overwrite pc to jump
    case STORE:
        if (operand < MEM_SIZE) memory[operand] = regs[reg];
        if (operand == 195) { handleDiskLoad(regs[reg]); sfx(memory[195] == 1 ? sfxChime : sfxError); }
        if (operand == 194) { handleFetch(regs[reg]);    sfx(memory[194] == 1 ? sfxChime : sfxError); }
        break;
    case MUL:regs[reg] = regs[reg] * regs[operand]; break;
    case JNZ:if (regs[reg] != 0) {
        pc = operand;
    }
            break;
    case MOV:regs[reg] = regs[operand]; break;
    case INC:regs[reg]++; break;
    case DEC:regs[reg]--; break;
    case STOREP:if (regs[operand] < MEM_SIZE)memory[regs[operand]] = regs[reg];
        break;
    case LOADP: if (regs[operand] < MEM_SIZE) regs[reg] = memory[regs[operand]]; break;
    case CMP: {
        int a = (int)regs[reg], b = (int)regs[operand];
        flagZero = (a == b);
        flagLess = (a < b);
        flagGreater = (a > b);
        break;
    }
    case JL:    if (flagLess) pc = operand; break;
    case JG:    if (flagGreater) pc = operand; break;
    case DIV:   regs[reg] = (regs[operand] != 0) ? (regs[reg] / regs[operand]) : 0; break;
    case MOD:   regs[reg] = (regs[operand] != 0) ? (regs[reg] % regs[operand]) : 0; break;
    case PUSH:  if (regs[15] > 0) memory[regs[15]--] = regs[reg]; break;
    case POP:   if (regs[15] < MEM_SIZE - 1) regs[reg] = memory[++regs[15]]; break;
    case CALL:  if (regs[15] > 0) memory[regs[15]--] = pc; pc = operand; break;
    case RET:   if (regs[15] < MEM_SIZE - 1) pc = memory[++regs[15]]; break;
    case VSYNC: vsyncMode = true; vsyncWait = true; break;
    case PRINTC: termChar((char)(regs[reg] & 0xFF)); break;
    case PUTC:   termChar((char)(operand & 0xFF)); break;
    }

}
void resetCPU() {
    pc = 0;
    running = true;
    flagZero = flagLess = flagGreater = false;
    vsyncWait = vsyncMode = false;
    autoRun = false;
    speed = 24;
    frameCount = 0;
    for (int i = 0; i < REG_SIZE; i++) {
        regs[i] = 0;
        prevRegs[i] = 0;
    }
    regs[15] = MEM_SIZE - 1; // R15 = Stack Pointer (SP)
    for (int i = 0; i < MEM_SIZE; i++) {
        memory[i] = 0;
        program[i] = "";
    }
    labelcount = 0;
    termClear();

}
bool loadAndAssemble(string filename,int baseAddr) {
    static string tempLines[MEM_SIZE];
    int maxLines = MEM_SIZE - baseAddr;
    int count = loadProgram(filename, tempLines, maxLines); // load into tempLines!
    if (count == -1) {
        return false;
    }
    int clearEnd = (baseAddr < APP_BASE) ? APP_BASE : SCREEN_START; // OS clears 0..2047; 
    //App clears 2048..4095
    for (int i = baseAddr; i < clearEnd; i++) { 
        memory[i] = 0;
        program[i] = "";
    }
    labelcount = 0;
    //--- Assembler ---
   //Pass 1: record all label positions.
    collectLabel(tempLines, count,baseAddr);
    //Pass 2: Turn each text into a 32 bit instruction and load it in memory
    for (int i = 0; i < count; i++) {
        program[baseAddr + i] = tempLines[i];
        memory[baseAddr+i] = assembleLine(tempLines[i]);
    }
    return true;
}
bool isNumber(string s) {
    if (s.empty() || s.length() > 5) return false;
    if (s.empty())return false;
    for (int i = 0; i < s.length(); i++) {
        if (!isdigit(s[i]))return false;
    }
    return true;
}
void drawRegisters() {
    int width = 95;
    int gap = 8;
    int height = 60;
    for (int i = 0; i < REG_SIZE; i++) {
        Color BoxColor = Color{ 45, 48, 66, 255 };
        int x = gap + (i % 4) * (gap + width);
        int y = gap + (i / 4) * (gap + height);
        if (prevRegs[i] != regs[i]) BoxColor = Color{ 160, 90, 255, 255 };
        DrawRectangle(x, y, width, height, BoxColor);
        DrawText(TextFormat("R%d", i), x + 6, y + 4, 18, LIGHTGRAY);
        DrawText(TextFormat("%u", regs[i]), x + 6, y + 28, 24, LIGHTGRAY);
    }
}
void drawStatus() {
    DrawText(TextFormat("CPU status: %s", (running ? "Running" : "Halted")), 435, 295, 18, LIGHTGRAY);
    DrawText(TextFormat("PC: %d", pc), 435, 320, 18, LIGHTGRAY);
    if (pc < MEM_SIZE) {
        DrawText(TextFormat("Instruction: %s", program[pc].c_str()), 435, 345, 18, Color{ 160, 90, 255, 255 });
    }
    DrawText("UP/DOWN = speed", 435, 455, 18, LIGHTGRAY);
    DrawText("R = restart    M = menu", 435, 480, 18, LIGHTGRAY);
    DrawText(TextFormat("Speed: %s", (speed == 1) ? "TURBO" : TextFormat("%d frames/step", speed)), 435, 395, 18, (speed == 1) ? ORANGE : LIGHTGRAY);
    DrawText("SPACE = step   A = auto-run   T = turbo", 435, 430, 18, LIGHTGRAY);
}
void drawTile() {
    Vector2 mouse = GetMousePosition();
    for (int i = 0; i < TILES; i++) {
        Rectangle box = t[i].r;
        if (CheckCollisionPointRec(mouse, t[i].r)) {
            if (!IsMouseButtonDown(MOUSE_LEFT_BUTTON)) {
                DrawRectangle((int)box.x + 4, (int)box.y + 10, (int)box.width, (int)box.height, Color{ 0,0,0,90 });
                box.y -= 6;                             // lift when the mouse is over it
            }                                           // while pressed: no lift, no shadow
        }
        DrawRectangleGradientEx(box, t[i].color, t[i].color, t[i].color2, t[i].color2);
        DrawText(t[i].text, (int)box.x + 5, (int)(box.y + box.height - 40), 20, WHITE);
    }
}
void drawMemory() {
    const int MEM_START = 20500;
    int width = 85;
    int gap = 8;
    int height = 55;
    DrawText("Memory:", 435, 8, 18, LIGHTGRAY);
    for (int i = 0; i < 16; i++) {
        Color BoxColor = Color{ 45, 48, 66, 255 };
        int x = 435 + (i % 4) * (gap + width);
        int y = 28 + gap + (i / 4) * (gap + height);
        DrawRectangle(x, y, width, height, BoxColor);
        DrawText(TextFormat("Addr%d", MEM_START + i), x + 5, y + 5, 16, LIGHTGRAY);
        DrawText(TextFormat("%u", memory[MEM_START + i]), x + 5, y + 28, 18, LIGHTGRAY);
    }
}
void updateAutoRun() {
    if (IsKeyPressed(KEY_A)) autoRun = !autoRun;
    if (IsKeyPressed(KEY_T)) {
        if (speed == 1) speed = 24;
        else { speed = 1; autoRun = true; }
    }
    if (IsKeyPressed(KEY_UP) && speed > 1) speed -= 3;
    if (speed < 1) speed = 1;
    if (IsKeyPressed(KEY_DOWN) && speed < 120) speed += 3;

    if (autoRun && running) {
        if (speed == 1) {
            vsyncWait = false;
            int limit = vsyncMode ? 200000 : 8;
            for (int i = 0; i < limit && running && !vsyncWait; i++) {
                step();
            }
        }
        else {
            frameCount++;
            if (frameCount >= speed) {
                step();
                frameCount = 0;
            }
        }
    }
}
void drawProgramListing() {
    DrawText("Program:", 10, 290, 20, LIGHTGRAY);
    int first = pc - 5;
    if (first < 0) first = 0;
    for (int i = 0; i < 12; i++) {
        int line = first + i;
        if (line >= MEM_SIZE || program[line].empty()) break;
        int y = 320 + i * 26;
        if (line == pc) DrawText(TextFormat("%d:  %s", line, program[line].c_str()), 20, y, 20, PURPLE);
        else DrawText(TextFormat("%d:  %s", line, program[line].c_str()), 20, y, 20, LIGHTGRAY);
    }
}
void drawScreen() {
    bool osMode = (currentFile == "os.txt");
    int cell = osMode ? 4 : 2;     // 128*4 = 512px in OS mode, 128*2 = 256px in tile mode
    int x0 = osMode ? 36 : 825;
    int y0 = osMode ? 56 : 40;

    if (osMode) {
        DrawText("RAY-OS DISPLAY", x0, 22, 22, SKYBLUE);
        DrawRectangle(x0 - 8, y0 - 8, SCREEN_W * cell + 15, SCREEN_W * cell + 15, Color{ 12, 14, 22, 255 });
        DrawRectangleLines(x0 - 8, y0 - 8, SCREEN_W * cell + 15, SCREEN_W * cell + 15, Color{ 60, 75, 105, 255 });
    }
    else {
        DrawText("Screen", x0, y0 - 22, 20, LIGHTGRAY);
    }
    for (int i = 0; i < SCREEN_W * SCREEN_W; i++) {
        unsigned int val = memory[SCREEN_START + i];
        pixels[i] = (val < 10) ? pal565[val] : (unsigned short)val;
    }
    UpdateTexture(screenTex, pixels);
    Rectangle src = { 0, 0, (float)SCREEN_W, (float)SCREEN_W };
    Rectangle dst = { (float)x0, (float)y0, (float)(SCREEN_W * cell), (float)(SCREEN_W * cell) };
    DrawTexturePro(screenTex, src, dst, Vector2{ 0, 0 }, 0, WHITE);
}
void handleDiskLoad(unsigned int appId) {
    string file = "";
    if (appId == 1) file = "snake.txt";
    else if (appId == 2) file = "walk.txt";
    else if (appId == 3) file = "fib.txt";
    if (!file.empty() && loadAndAssemble(file, APP_BASE)) {
        memory[195] = 1; // loaded OK!
    }
    else {
        memory[195] = 0; // failed
    }
}
void handleFetch(unsigned int siteId) {
    string url = "";
    if (siteId == 1) url = "https://wttr.in/?format=3";
    else if (siteId == 2) url = "https://api.adviceslip.com/advice";
    else if (siteId == 3) url = "https://v2.jokeapi.dev/joke/Programming?format=txt&type=single&safe-mode";
    else if (siteId == 4) url = "https://api.wheretheiss.at/v1/satellites/25544";

    if (url.empty()) { memory[194] = 0; return; }          // unknown site ID

    string cmd = "curl -s -m 5 -o fetch.txt \"" + url + "\"";
    int result = system(cmd.c_str());                      // run curl, save to fetch.txt
    if (result != 0) { memory[194] = 0; return; }          // curl failed

    ifstream file("fetch.txt");
    if (!file.is_open()) { memory[194] = 0; return; }

    string line;
    int lines = 0;
    while (lines < TERM_LINES - 1 && getline(file, line)) {
        for (char c : line) termChar(c);                   // send each character to the terminal
        termChar('\n');
        lines++;
    }
    memory[194] = 1;                                       // success
}
Sound makeTone(float f1, float f2, float secs, float vol) {
    int rate = 44100;
    int n = (int)(rate * secs);
    short* data = (short*)malloc(n * sizeof(short));
    float phase = 0;
    for (int k = 0; k < n; k++) {
        float t = (float)k / n;                    // 0 -> 1 over the sound
        float f = f1 + (f2 - f1) * t;              // current frequency
        phase += 2 * PI * f / rate;
        data[k] = (short)(sin(phase) * 32000 * vol * (1 - t));
    }
    Wave w;
    w.frameCount = n; w.sampleRate = rate; w.sampleSize = 16; w.channels = 1; w.data = data;
    Sound s = LoadSoundFromWave(w);
    UnloadWave(w);
    return s;
}