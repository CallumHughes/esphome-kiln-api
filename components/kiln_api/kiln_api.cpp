#include "kiln_api.h"
#include "esphome.h"
#include <cmath>

namespace esphome {
namespace kiln_api {

static const char *TAG = "kiln_api_0.2.2";
// largest schedule request body accepted, in bytes (exclusive)
static const size_t MAX_BODY_SIZE = 4096;


void KilnApi::setup() {
  this->time_->add_on_time_sync_callback([this]() {
    ESP_LOGI(TAG, "Clock synchronized via NTP");
  });

  base_->add_handler(this);
}

void KilnApi::dump_config() {
  ESP_LOGCONFIG(TAG, "Listening on path '/kiln'");
}

bool KilnApi::canHandle(AsyncWebServerRequest *request) const {
  char url_buf[513] = {};
  request->url_to(url_buf);
  std::string_view url(url_buf);
  if (url.starts_with("/kiln/")) {
    return true;
  }
  return false;
}

void KilnApi::handle_state_request(AsyncWebServerRequest *request) {
  if (request->method() != HTTP_GET) {
    request->send(405, "text/plain", "Method Not Allowed");
    return;
  }
  // No 304 short-circuit, even when If-None-Match matches. web_server_idf maps
  // only a fixed set of status codes and sends 500 for anything else: 200/404/409
  // on 2026.5, plus 204/400/401/422 from 2026.7. 304 is unmapped in every release
  // to date, including dev, so a conditional GET would answer 500 and the client
  // would read it as a dead API. The ETag header stays so the short-circuit can
  // be restored if 304 is ever mapped.
  char etag[16];
  snprintf(etag, sizeof(etag), "\"%u\"", this->state_etag_);
  std::string state_json = this->get_state();
  AsyncWebServerResponse *response = request->beginResponse(200, "application/json", state_json);
  response->addHeader("ETag", etag);
  request->send(response);
}

void KilnApi::handle_cancel_request(AsyncWebServerRequest *request) {
  if (request->method() == HTTP_OPTIONS) {
    AsyncWebServerResponse *response = request->beginResponse(200, "text/plain");
    response->addHeader("Access-Control-Allow-Methods", "OPTIONS, POST");
    response->addHeader("Access-Control-Allow-Headers", "*");
    response->addHeader("Access-Control-Max-Age", "86400");
    request->send(response);
  } else if (request->method() == HTTP_POST) {
    ESP_LOGI(TAG, "Cancelled schedule %s, shutdown kiln", this->schedule_name.c_str());
    this->reset_progress();
    this->pending_mode_ = climate::CLIMATE_MODE_OFF;
    this->pending_mode_change_ = true;
    AsyncWebServerResponse *response = request->beginResponse(200, "application/json", "{\"status\": \"ok\"}");
    request->send(response);
  } else {
    request->send(405, "text/plain", "Method Not Allowed");
  }
}

void KilnApi::handle_schedule_request(AsyncWebServerRequest *request) {
  if (request->method() == HTTP_OPTIONS) {
    // basic CORS response. 200 rather than 204 for back-compat: 204 is only
    // representable from ESPHome 2026.7 onwards (see handle_state_request).
    AsyncWebServerResponse *response = request->beginResponse(200, "text/plain");
    response->addHeader("Access-Control-Allow-Methods", "OPTIONS, POST");
    response->addHeader("Access-Control-Allow-Headers", "*");
    response->addHeader("Access-Control-Max-Age", "86400");
    request->send(response);

  } else if (request->method() == HTTP_POST) {
    // reject if temperature sensor is not reporting valid data
    if (std::isnan(kiln_->current_temperature)) {
      AsyncWebServerResponse *err = request->beginResponse(500, "application/json",
        "{\"status\": \"error\", \"reason\": \"temperature sensor not ready\"}");
      request->send(err);
      return;
    }

    // web_server_idf delivers application/json bodies through handleBody() before
    // calling handleRequest(), so the body is already buffered in body_. It only
    // belongs to this request if it is complete and matches this request's
    // Content-Length: an earlier request that dropped mid-body never reaches
    // handleRequest(), so its partial body can still be sitting in body_.
    bool body_complete = !this->body_.empty() && this->body_.size() == this->body_total_ &&
                         request->contentLength() == this->body_total_;
    if (this->body_too_large_ || !body_complete) {
      AsyncWebServerResponse *err = request->beginResponse(500, "application/json",
        "{\"status\": \"error\", \"reason\": \"invalid or missing JSON body\"}");
      request->send(err);
      return;
    }
    ESP_LOGD(TAG, "Received body: %s", this->body_.c_str());

    // parse and validate into locals first, so a rejected request leaves any
    // running schedule untouched
    bool parse_ok = false;
    std::string parse_error;
    std::string name;
    std::vector<std::array<int, 3>> steps;
    json::parse_json(this->body_, [&](JsonObject x) -> bool {
      if (x["name"].is<JsonVariant>() && x["schedule"].is<JsonVariant>()) {
        JsonArrayConst parsed = x["schedule"].as<JsonArrayConst>();
        if (parsed.size() == 0) {
          parse_error = "schedule must not be empty";
          return true;
        }
        for (JsonVariantConst step : parsed) {
          JsonArrayConst arr = step.as<JsonArrayConst>();
          if (arr.size() != 3) {
            parse_error = "each step must have exactly 3 values [ramp, target, hold]";
            return true;
          }
          int ramp_val = arr[0].as<int>();
          int target_val = arr[1].as<int>();
          int hold_val = arr[2].as<int>();
          if (ramp_val <= 0 || ramp_val > 9999) {
            parse_error = "ramp must be between 1 and 9999 (deg/h)";
            return true;
          }
          if (target_val <= 0 || target_val > 1400) {
            parse_error = "target temperature must be between 1 and 1400";
            return true;
          }
          if (hold_val < 0 || hold_val > 43200) {
            parse_error = "hold must be between 0 and 43200 minutes";
            return true;
          }
          steps.push_back({ramp_val, target_val, hold_val});
        }
        name = x["name"].as<std::string>();
        parse_ok = true;
      }
      return true;
    });
    if (!parse_ok) {
      std::string reason = parse_error.empty() ? "missing name or schedule key in JSON" : parse_error;
      std::string body = "{\"status\": \"error\", \"reason\": \"" + reason + "\"}";
      AsyncWebServerResponse *err = request->beginResponse(500, "application/json", body);
      request->send(err);
      return;
    }

    // request is valid: replace any current progress with the new schedule
    this->reset_progress();
    // set the target temperature to the current temperature for the update loop to start at the right temp
    kiln_->target_temperature = kiln_->current_temperature;
    // set the schedule start temperature to the current (rounded to nearest degree)
    this->schedule_start_temperature = static_cast<int>(lroundf(kiln_->target_temperature));
    this->schedule_name = std::move(name);
    this->schedule = std::move(steps);

    ESP_LOGI(TAG, "Starting schedule %s, heating kiln", this->schedule_name.c_str());
    auto now = this->time_->now();
    this->started_at_ = now.is_valid() ? now.timestamp : 0;
    this->pending_mode_ = climate::CLIMATE_MODE_HEAT;
    this->pending_mode_countdown_ = 2;
    this->pending_mode_change_ = true;
    AsyncWebServerResponse *response = request->beginResponse(200, "application/json", "{\"status\": \"ok\"}");
    request->send(response);
  } else {  // unsupported method
    request->send(405, "text/plain", "Method Not Allowed");
  }
}

void KilnApi::handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
  if (index == 0) {
    this->body_.clear();
    this->body_total_ = total;
    this->body_too_large_ = total >= MAX_BODY_SIZE;
    if (!this->body_too_large_)
      this->body_.reserve(total);
  }
  if (!this->body_too_large_)
    this->body_.append(reinterpret_cast<const char *>(data), len);
}

void KilnApi::handleRequest(AsyncWebServerRequest *request) {
  this->dispatch_request_(request);
  // a buffered body belongs to this request only
  this->body_.clear();
  this->body_too_large_ = false;
  this->body_total_ = 0;
}

void KilnApi::dispatch_request_(AsyncWebServerRequest *request) {
  char url_buf[513] = {};
  request->url_to(url_buf);
  std::string_view url(url_buf);
  std::string_view path = url.substr(5);  // strip /kiln
  if (path == "/schedule") {
    this->handle_schedule_request(request);
    return;
  }
  if (path == "/schedule/cancel") {
    this->handle_cancel_request(request);
    return;
  }
  if (path == "/state") {
    this->handle_state_request(request);
    return;
  }
  request->send(404, "text/plain", "Not Found");
}

bool KilnApi::isRequestHandlerTrivial() const { return false; }

RequestHandler::RequestHandler(KilnApi *parent) {
  parent->set_request_handler(this);
}

void KilnApi::set_kiln_mode(climate::ClimateMode mode) {
  auto call = kiln_->make_call();
  call.set_mode(mode);
  call.perform();
}

void KilnApi::reset_progress() {
  this->schedule.clear();
  this->schedule_name = "";
  this->current_step = 0;
  this->remaining_hold = -1;
  this->started_at_ = 0;
  this->pending_mode_change_ = false;
  this->pending_mode_countdown_ = 0;
  this->kiln_->target_temperature = 0;
  this->state_etag_++;
}

std::string KilnApi::get_state() {
  return json::build_json([this](JsonObject root) {
    root["step"] = this->current_step;
    root["running"] = !this->schedule.empty();
    root["started_at"] = this->started_at_;
    root["start_temperature"] = this->schedule_start_temperature;
    root["temperature"] = this->kiln_->current_temperature;
    root["target_temperature"] = this->kiln_->target_temperature;
    root["schedule"]["name"] = this->schedule_name;
    root["schedule"]["steps"] = this->schedule;
  });
}

// controlloop, called every second
void KilnApi::update() {
  if (this->pending_mode_change_) {
    if (this->pending_mode_countdown_ > 0) {
      this->pending_mode_countdown_--;
      return;
    }
    ESP_LOGI(TAG, "Applying pending mode change: mode=%d", (int)this->pending_mode_);
    this->pending_mode_change_ = false;
    this->set_kiln_mode(this->pending_mode_);
    return;
  }
  if (this->schedule.empty()) {
    return;
  }

  // shutdown kiln when last step done
  if(this->current_step >= (int)this->schedule.size()) {
    ESP_LOGI(TAG, "Shutdown kiln: current_step=%d schedule_size=%d", this->current_step, (int)this->schedule.size());
    this->reset_progress();
    this->set_kiln_mode(climate::CLIMATE_MODE_OFF);
    return;
  }

  // invalidate ETag (temperature changes each second)
  this->state_etag_++;

  // extract data
  int ramp = this->schedule[current_step][0];
  int target = this->schedule[current_step][1];
  int hold = this->schedule[current_step][2];
  // divide 3600 to make ramp per second 1s
  float ramp_calculated = (float)ramp / (float)3600;
  // derive ramp start from schedule data (step 0 uses start temp, others use previous step target)
  float ramp_start = (current_step == 0)
      ? (float)this->schedule_start_temperature
      : (float)this->schedule[current_step - 1][1];
  bool heating_step = target >= ramp_start;

  // if cooling cycle, negate ramp_calculated
  if(!heating_step) {
    ramp_calculated = -ramp_calculated;
  }

  // calculate new target temperature
  float new_target = kiln_->target_temperature + ramp_calculated;
  // when overshoot, just set target
  if((heating_step && new_target >= target) || (!heating_step && new_target <= target)) {
    new_target = target;
  }

  // check if target from step reached
  if (
    this->remaining_hold < 0
    && (
      // heating step, target must equal new_target to make sure the time is long enough
      // otherwise might exit early when target target temperature is reached prematurely
      (heating_step && kiln_->current_temperature >= target  && target == new_target)
      ||
      // cooling step
      (!heating_step && kiln_->current_temperature <= target && target == new_target)
    )
  ) {
    ESP_LOGI(TAG, "Target reached: step=%d current_temp=%.2f target=%d new_target=%.2f",
             this->current_step, kiln_->current_temperature, target, new_target);
    if (hold > 0) {
      // set seconds to hold (hold is validated <= 43200 minutes, so hold * 60 <= 2592000, safe for int)
      this->remaining_hold = hold * 60;
      ESP_LOGI(TAG, "Hold started, duration: %ih %im %is", this->remaining_hold/3600, (this->remaining_hold % 3600) /60, this->remaining_hold % 60);
    } else {
      // move to next step, no hold
      current_step++;
      ESP_LOGI(TAG, "Moving to step %i in schedule", this->current_step);
      return;
    }
  }
  // debug: log while final step's ramp is done but waiting for actual temp to reach target
  if (this->current_step == (int)this->schedule.size() - 1
      && this->remaining_hold < 0
      && new_target == (float)target) {
    ESP_LOGD(TAG, "Final step ramp done, waiting for temp: current=%.2f target=%d",
             kiln_->current_temperature, target);
  }

  // prepare when hold is at last iteration, next iteration will use new schedule
  if (this->remaining_hold == 1) {
    // reset hold
    this->remaining_hold = -1;
    // move to next step
    this->current_step++;
    if (this->current_step >= (int)this->schedule.size()) {
      ESP_LOGI(TAG, "Hold done, schedule complete");
    } else {
      ESP_LOGI(TAG, "Hold done, moving to step %d", this->current_step);
    }
    return;
  // just keep the hold going
  } else if (this->remaining_hold > 1) {
    this->remaining_hold--;
    ESP_LOGD(TAG, "Hold time remaining: %ih %im %is", this->remaining_hold/3600, (this->remaining_hold % 3600) /60, this->remaining_hold % 60);
    return;
  }

  if (new_target != kiln_->target_temperature) {
    ESP_LOGD(TAG, "Ramp: step=%d %s start=%.2f target=%d new_target=%.2f current=%.2f",
             this->current_step, heating_step ? "heating" : "cooling",
             ramp_start, target, new_target, kiln_->current_temperature);
    kiln_->target_temperature = new_target;
  }
}

}  // namespace kiln_api
}  // namespace esphome

// https://arduinojson.org/v6/how-to/create-converters-for-stl-containers/
namespace ArduinoJson {
template <typename T>
struct Converter<std::vector<T> > {
  static void toJson(const std::vector<T>& src, JsonVariant dst) {
    JsonArray array = dst.to<JsonArray>();
    for (T item : src)
      array.add(item);
  }

  static std::vector<T> fromJson(JsonVariantConst src) {
    std::vector<T> dst;
    for (T item : src.as<JsonArrayConst>())
      dst.push_back(item);
    return dst;
  }

  static bool checkJson(JsonVariantConst src) {
    JsonArrayConst array = src;
    bool result = array;
    for (JsonVariantConst item : array)
      result &= item.is<T>();
    return result;
  }
};
}  // namespace ArduinoJson

namespace ArduinoJson {
template <typename T, size_t N>
struct Converter<std::array<T, N> > {
  static void toJson(const std::array<T, N>& src, JsonVariant dst) {
    JsonArray array = dst.to<JsonArray>();
    for (T item : src)
      array.add(item);
  }

  static std::array<T, N> fromJson(JsonVariantConst src) {
    std::array<T, N> dst;
    size_t idx = 0;
    for (T item : src.as<JsonArrayConst>())
      dst[idx++] = item;
    return dst;
  }

  static bool checkJson(JsonVariantConst src) {
    JsonArrayConst array = src;
    bool result = array;
    size_t size = 0;
    for (JsonVariantConst item : array) {
      result &= item.is<T>();
      size++;
    }
    return result && size == N;
  }
};
}  // namespace ArduinoJson
