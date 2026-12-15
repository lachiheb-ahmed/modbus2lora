/* Host-side stand-in for the Arduino core. Declarations only: tests/sim/sim_runtime.cpp provides the behaviour. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include "freertos_min.h"
typedef uint8_t byte;
#define HIGH 1
#define LOW 0
#define INPUT 0
#define OUTPUT 1
#define A0 0
#define SERIAL_8N1 0
#define SERIAL_8E1 1
#define SERIAL_8O1 2
#define SERIAL_8N2 3
#define SERIAL_8E2 4
#define SERIAL_8O2 5
enum { PA8 = 8, PA9 = 9, PA10 = 10, PB4 = 20, PB5 = 21, PB6 = 22, PC6 = 38, PC7 = 39 };
unsigned long millis();
unsigned long micros();
void delay(unsigned long);
void pinMode(int, int);
void digitalWrite(int, int);
int digitalRead(int);
int analogRead(int);
long random(long);
long random(long, long);
void randomSeed(unsigned long);
size_t strlcpy(char *, const char *, size_t);
void configTime(long, long, const char *, const char * = nullptr);
class Print {
public:
    virtual ~Print() {}
    virtual size_t write(uint8_t) = 0;
    virtual size_t write(const uint8_t *, size_t n);
    virtual void flush() {}
    size_t print(const char *);
    size_t println(const char *);
    size_t println();
    int printf(const char *, ...) __attribute__((format(printf, 2, 3)));
};
class Stream : public Print {
public:
    virtual int available() = 0;
    virtual int read() = 0;
};
class HardwareSerial : public Stream {
public:
    HardwareSerial(uint32_t rx, uint32_t tx);
    explicit HardwareSerial(int id);
    void begin(uint32_t, uint32_t = SERIAL_8N1, int = -1, int = -1);
    void end();
    void setRxBufferSize(size_t);
    int available() override;
    int read() override;
    size_t write(uint8_t) override;
    size_t write(const uint8_t *, size_t) override;
    void flush() override;
private:
    int role_;
    int idx_;
};
extern HardwareSerial Serial;
