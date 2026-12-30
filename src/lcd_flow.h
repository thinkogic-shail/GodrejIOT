#pragma once
#include <Arduino.h>
namespace LcdFlow {
void begin();
bool active();
void loop(bool maintenance);
void publish(bool connected);
bool heartbeatAllowed();
bool acknowledge(const String& json);
String statusJson();
}
