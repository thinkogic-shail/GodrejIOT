#include "time_sync.h"
#include <sys/time.h>
#include <math.h>
#include "storage.h"
#include <atomic>

static std::atomic<int> timezoneMinutes{330};

static void applyTimezone(int minutes) {
  char zone[24];
  // POSIX TZ signs are the inverse of ISO UTC offsets.
  snprintf(zone, sizeof(zone), "UTC%c%d:%02d", minutes < 0 ? '+' : '-', abs(minutes) / 60, abs(minutes) % 60);
  setenv("TZ", zone, 1);
  tzset();
  timezoneMinutes.store(minutes);
}

void TimeSync::begin() {
  int minutes = Storage::loadTimezone();
  applyTimezone(minutes >= -720 && minutes <= 840 ? minutes : 330);
}

void TimeSync::startWifiSync() {
  // SNTP runs asynchronously and retries/resynchronizes in the network stack.
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  applyTimezone(timezoneMinutes.load());
}

bool TimeSync::isValid() {
  time_t epoch = time(nullptr);
  return epoch >= 1735689600LL && epoch < 4102444800LL; // 2025 .. 2099
}

time_t TimeSync::now() {
  return isValid() ? time(nullptr) : 0;
}

bool TimeSync::setFromModem(int year, int month, int day, int hour,
                            int minute, int second, float timezoneHours) {
  if (year < 2025 || year > 2099 || month < 1 || month > 12 || day < 1 ||
      day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
      second < 0 || second > 59 || !isfinite(timezoneHours) ||
      timezoneHours < -12 || timezoneHours > 14) return false;
  // Convert modem wall time to UTC independently of the display timezone.
  const int y = year - (month <= 2);
  const int era = y / 400;
  const unsigned yoe = y - era * 400;
  const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const int64_t days = era * 146097LL + doe - 719468;
  const time_t wall = days * 86400 + hour * 3600 + minute * 60 + second;
  tm check;
  gmtime_r(&wall, &check);
  if (check.tm_year != year - 1900 || check.tm_mon != month - 1 || check.tm_mday != day) return false;
  time_t epoch = wall - lroundf(timezoneHours * 3600);
  if (epoch < 1735689600LL || epoch >= 4102444800LL) return false;
  timeval tv = {epoch, 0};
  return settimeofday(&tv, nullptr) == 0;
}

String TimeSync::format(time_t epoch, const char* pattern) {
  if (!epoch) return "";
  tm local;
  localtime_r(&epoch, &local);
  char buffer[32];
  return strftime(buffer, sizeof(buffer), pattern, &local) ? String(buffer) : String();
}

int TimeSync::offsetMinutes() { return timezoneMinutes.load(); }

String TimeSync::timezone() {
  int minutes = timezoneMinutes.load();
  char value[8];
  snprintf(value, sizeof(value), "%c%02d:%02d", minutes < 0 ? '-' : '+', abs(minutes) / 60, abs(minutes) % 60);
  return String(value);
}

bool TimeSync::setTimezone(const String& value) {
  if (value.length() != 6 || (value[0] != '+' && value[0] != '-') || value[3] != ':') return false;
  for (int i : {1, 2, 4, 5}) if (value[i] < '0' || value[i] > '9') return false;
  int hours = (value[1] - '0') * 10 + value[2] - '0';
  int minutes = (value[4] - '0') * 10 + value[5] - '0';
  if (minutes > 59) return false;
  int offset = (hours * 60 + minutes) * (value[0] == '-' ? -1 : 1);
  if (offset < -720 || offset > 840 || !Storage::saveTimezone(offset)) return false;
  applyTimezone(offset);
  return true;
}
