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
using namespace std;
const int TILES = 3;
struct tile {
    const char *text;//text shown on tile
    const char *filename;//file name which it loads
    Color color;//color of tile
    Rectangle r;
};
tile t[TILES] = { { "Fibonacci","fibnocci.txt",ORANGE,{ 290,120,300,140 } },{ "Countdown","countdown.txt"
       ,BLUE,{ 610,120,300,300 } } ,{ "STORE","store.txt",DARKBLUE,{ 290,280,140,140 } } };
string currentFile;
// Global on purpose: collectLabel fills it, findLabel reads it,
// so both functions must be able to see the same arrays.
const int MEM_SIZE = 1024;
const int REG_SIZE = 16;
const int MAX_LABELS = 50;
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
void collectLabel(string[], int);
//load program from a file
int loadProgram(string, string[], int);
//CPU runs one instruction at a time
void step();
//set pc to 0,running to true and clear regs[] and memory[]
void resetCPU();
//it loads file, collect labels and runs assembleLine to assemble each line 
//and store 32 bit result in memory[i]
bool loadAndAssemble(string);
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
int main()
{
    InitWindow(1200, 700, "Virtual 32-bit CPU");
    SetTargetFPS(60);

    while (!WindowShouldClose()) {
        BeginDrawing();
        if (inMenu) {
            ClearBackground(Color{ 90,0,100,255 });
            drawTile();
            for (int i = 0; i < TILES; i++) {
                if (CheckCollisionPointRec(GetMousePosition(), t[i].r) && IsMouseButtonPressed(MOUSE_LEFT_BUTTON)) {
                    resetCPU();
                    if (loadAndAssemble(t[i].filename)) {
                        inMenu = false;
                        currentFile = t[i].filename;
                    }
                }
            }
        }
        else {
            ClearBackground(RAYWHITE);//Changes to RAY WHITE in case it is not in Menu
            drawRegisters();
            drawMemory();
            drawStatus();
            if (IsKeyPressed(KEY_SPACE)) step();        // one instruction per Space press
            if (IsKeyPressed(KEY_R)) {
                resetCPU();
                loadAndAssemble(currentFile);
            }
            if (IsKeyPressed(KEY_M)) {
                inMenu = true;
            }
        }
        EndDrawing();
    }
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
    size_t pos = line.find(':');
    if (pos != string::npos) {
        line = line.substr(pos + 1);
    }
    splitLine(line, x, y, z);
    int opcode = getOpcode(x);
    int reg = 0;
    int operand = 0;
    switch (opcode) {
    case HALT: break; //HALT
    case LOADI: case LOAD: case STORE: reg = regNumber(y);    // register + number
        if (!isNumber(z)) {
            cout << "Bad number at a line " << line << endl;
            return 0;
        }
        operand = stoi(z); break;
    case ADD:case SUB:case MUL:case MOV:reg = regNumber(y); // register + register
        operand = regNumber(z); break;
    case PRINT:case INC:case DEC: reg = regNumber(y); break; // register only
    case JMP:                              //if it starts with digit then operand is a plain 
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
    if ((opcode == LOAD || opcode == STORE || opcode == JMP || opcode == JZ || opcode == JNZ)
        && operand >= MEM_SIZE) {
        cout << "Address out of range in line " << line << endl;
        return 0;
    }
    // Pack the three fields into one 32-bit number
    return (opcode << 24) | (reg << 16) | operand;
}
//if first word ends with ':',it is a label
//and it store its name(without the colon) and the slot (line number)
void collectLabel(string program[], int count) {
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
                labelSlot[labelcount] = i;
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
    if (!file.is_open()) {//returns -1 if file cant be opened
        return -1;
    }
    int count = 0;
    string line;
    while (count < maxlines && getline(file, line)) {
        if (line.find_first_not_of(" \t") == string::npos) {
            continue;//check if line contains just space.
        }
        else {
            program[count] = line;
            count++;
        }
    }
    return count;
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
    case HALT:running = false; break;
    case LOADI:regs[reg] = operand; break;   // operand is the value itself
    case LOAD:regs[reg] = memory[operand]; break;    //operand is address
    case ADD:regs[reg] = regs[operand] + regs[reg]; break;   //operand is register number because 
        //ADD R1,R2 R1=R1+R2
    case PRINT:cout << regs[reg] << endl; break;
    case SUB:regs[reg] = regs[reg] - regs[operand]; break;
    case JMP:pc = operand; break;
    case JZ:if (regs[reg] == 0)pc = operand; break;   //overwrite pc to jump
    case STORE:memory[operand] = regs[reg]; break;    //stores register values in memory
        //whose slot is determined by operand
    case MUL:regs[reg] = regs[reg] * regs[operand]; break;
    case JNZ:if (regs[reg] != 0) {
        pc = operand;
    }
            break;
    case MOV:regs[reg] = regs[operand]; break;
    case INC:regs[reg]++; break;
    case DEC:regs[reg]--; break;
    }
}
void resetCPU() {
    pc = 0;
    running = true;
    for (int i = 0; i < REG_SIZE; i++) {
        regs[i] = 0;
        prevRegs[i] = 0;
        program[i] = "";
    }
    for (int i = 0; i < MEM_SIZE; i++) {
        memory[i] = 0;
    }
    labelcount = 0;

}
bool loadAndAssemble(string filename) {
    int count = loadProgram(filename, program, MEM_SIZE); //number of lines in program[]
    if (count == -1) {
        return false;
    }
    //--- Assembler ---
   //Pass 1: record all label positions.
    collectLabel(program, count);
    //Pass 2: Turn each text into a 32 bit instruction and load it in memory
    for (int i = 0; i < count; i++) {
        memory[i] = assembleLine(program[i]);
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
    int width = 130;
    int gap = 10;
    int height = 75;
    for (int i = 0; i < REG_SIZE; i++) {
        Color BoxColor = LIGHTGRAY;
        int x = gap + (i % 4) * (gap + width);
        int y = gap + (i / 4) * (gap + height);
        if (prevRegs[i] != regs[i])BoxColor = YELLOW;
        DrawRectangle(x, y, width, height, BoxColor);
        DrawText(TextFormat("R%d", i), x + 8, y + 6, 20, BLACK);
        DrawText(TextFormat("%u", regs[i]), x + 8, y + 36, 30, BLACK);
    }
}
void drawStatus() {
    DrawText(TextFormat("CPU status: %s", (running ? "Running" : "Halted")),10,375,20,BLACK);
    DrawText(TextFormat("PC: %d", pc), 10,400,20,BLACK);
    if (pc < MEM_SIZE) {
        DrawText(TextFormat("Instruction: %s", program[pc].c_str()), 10, 425, 20, BLACK);
    }
}
void drawTile() {
    for (int i = 0; i < TILES; i++) {
        DrawRectangleRec(t[i].r, t[i].color);
        DrawText(t[i].text, t[i].r.x + 5, t[i].r.y + t[i].r.height - 40, 20, WHITE);
    }
}
void drawMemory() {
    const int MEM_START = 100;
    int width = 110;
    int gap = 10;
    int height = 60;
    DrawText("Memory: ", 620, 10, 20, BLACK);
    for (int i = 0; i < 16; i++) {
        Color BoxColor = LIGHTGRAY;
        int x = 620+gap + (i % 4) * (gap + width);
        int y = 20 + gap + (i / 4) * (gap + height);
        DrawRectangle(x, y, width, height, BoxColor);
        DrawText(TextFormat("Addr%d", MEM_START+i), x + 8, y + 6, 20, BLACK);
        DrawText(TextFormat("%u", memory[MEM_START+i]), x + 8, y + 36, 20, BLACK);
    }
}