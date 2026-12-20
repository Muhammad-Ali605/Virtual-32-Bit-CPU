#include <iostream>
#include<string>
#include<sstream>
using namespace std;
string labelNames[10];
int labelSlot[10] = { 0 };
int labelcount = 0;
int findLabel(string);
//split instruction into mnemonic,register and operand
void splitLine(string, string&, string&, string&);
//convert mnemonic to opcode
int getOpcode(string);
//convert reg(e.g R1) to its register number(e.g 1)
int regNumber(string);
//join all parts to form a instruction
unsigned short assembleLine(string);
void collectLabel(string[], int);
const int HALT = 0;
const int LOADI = 1;
const int LOAD = 2;
const int ADD = 3;
const int PRINT = 4;
const int STORE = 5;
const int SUB = 6;
const int JMP = 7;
const int JZ = 8;
int main()
{
    unsigned short memory[256] = { 0 };
    unsigned short regs[8] = { 0 };
    int pc = 0;
    string program[] = {
     "LOADI R1,3",
     "LOADI R2,1",
     "loop: JZ R1,end",
     "PRINT R1",
     "SUB R1,R2",
     "JMP 2",
     "end: HALT"
    };
    int count = 7;
    for (int i = 0; i < count; i++) {
        memory[i] = assembleLine(program[i]);
    }
    bool running = true;
    while (running) {
        unsigned short ins = memory[pc];
        pc++;
        int opcode = ins >> 11;
        int reg = ins >> 8 & 0x7;
        int operand = ins & 0xFF;
        switch (opcode) {
        case HALT:running = false; break;
        case LOADI:regs[reg] = operand; break;
        case LOAD:regs[reg] = memory[operand]; break;
        case ADD:regs[reg] = regs[operand] + regs[reg]; break;
        case PRINT:cout << regs[reg] << endl; break;
        case SUB:regs[reg] = regs[reg] - regs[operand]; break;
        case JMP:pc = operand; break;
        case JZ:if (regs[reg] == 0)pc = operand; break;
        case STORE:memory[operand] = regs[reg]; break;
        }
    }
}
void splitLine(string line, string& a, string& b, string& c) {
    for (int i = 0; i < line.length(); i++) {
        if (line[i] == ',') {
            line[i] = ' ';
        }
    }
    stringstream ss(line);
    ss >> a;
    ss >> b;
    ss >> c;
}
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
    else return-1;
}
int regNumber(string y) {
    if (y.length() == 2 && y[0] == 'R' && (y[1] >= '0' && y[1] <= '7')) {
        return y[1] - '0';
    }
    else return -1;
}
unsigned short assembleLine(string line) {
    string x, y, z;
    splitLine(line, x, y, z);
    int opcode = getOpcode(x);
    int reg = 0;
    int operand = 0;
    switch (opcode) {
    case HALT: break; //HALT
    case LOADI: case LOAD: case STORE:case JZ: reg = regNumber(y);
        operand = stoi(z); break;
    case ADD:case SUB: reg = regNumber(y);
        operand = regNumber(z); break;
    case PRINT: reg = regNumber(y); break;
    case JMP:operand = stoi(y); break;
    default: cout << "Unknown instruction: " << x << endl;
        return 0;
    }
    return (opcode << 11) | (reg << 8) | operand;
}
void collectLabel(string program[], int count) {
    for (int i = 0; i < count; i++) {
        stringstream ss(program[i]);
        string label;
        ss >> label;
        if (!label.empty() && label[label.length() - 1] == ':') {
            cout << label << " " << i << endl;
            string name = label.substr(0, label.length() - 1);
            labelNames[labelcount] = name;
            labelSlot[labelcount] = i;
            labelcount++;
        }
    }
}
int findLabel(string name) {
    for (int i = 0; i < labelcount; i++) {
        if (labelNames[i] == name) {
            return labelSlot[i];
        }
    }
    return -1;
}