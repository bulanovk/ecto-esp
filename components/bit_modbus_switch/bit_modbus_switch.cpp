#include "bit_modbus_switch.h"

#include "esphome/core/log.h"

#include <array>

namespace esphome::bit_modbus_switch {

static const char *const TAG = "bit_modbus_switch";

RegisterState *get_register_state(uint16_t address) {
  static std::map<uint16_t, RegisterState> registry;
  return &registry[address];
}

void BitModbusSwitch::setup() {
  this->reg_ = get_register_state(this->write_address());
  // Arm one re-send for the first poll response. A command issued before this register was ever read is
  // refused ("value unknown yet") and would otherwise never be retried. Switches that were not commanded
  // seed desired_ from that same response, so write_state() sees no change and stays silent for them.
  this->resync_pending_ = true;
}

void BitModbusSwitch::write_state(bool state) {
  // Record the intent before any early return: a write refused or lost while the module is offline must still
  // be re-sent once it answers again (see request_resync()).
  this->desired_ = state;
  this->has_desired_ = true;
  if (this->reg_ == nullptr)
    this->reg_ = get_register_state(this->write_address());
  LockGuard guard(this->reg_->mutex);
  if (!this->reg_->known) {
    // No poll response yet: writing a guessed value could clobber the other 9 channels.
    ESP_LOGW(TAG, "'%s': register 0x%04X value unknown yet, refusing write", this->get_name().c_str(),
             this->write_address());
    return;
  }
  const uint16_t current = this->reg_->last_value;
  const uint16_t merged = state ? (current | this->bitmask) : (current & ~this->bitmask);
  if (merged == current) {
    ESP_LOGD(TAG, "'%s': no change, skipping write", this->get_name().c_str());
    this->publish_state(state);
    return;
  }
  ESP_LOGD(TAG, "'%s': register 0x%04X: 0x%04X -> 0x%04X (bit 0x%04X %s)", this->get_name().c_str(),
           this->write_address(), current, merged, (unsigned) this->bitmask, ONOFF(state));
  // FC 0x10 carries the same register value in a different frame shape; the relay blocks answer only
  // that one, so the merge result is identical either way and only the function code differs.
  bool queued;
  if (this->use_write_multiple_) {
    const std::array<uint16_t, 1> values{merged};
    queued = this->write_multiple_registers(this->write_address(), values);
  } else {
    queued = this->write_single_register(this->write_address(), merged);
  }
  if (!queued) {
    ESP_LOGW(TAG, "'%s': write refused by hub, state not published", this->get_name().c_str());
    return;
  }
  // Optimistic registry update, still under the lock: a second switch toggled in this same loop
  // cycle must read the merged value, not the pre-write snapshot.
  this->reg_->last_value = merged;
  this->publish_state(state);
}

void BitModbusSwitch::parse_and_publish(std::span<const uint8_t> data) {
  if (this->reg_ == nullptr)
    this->reg_ = get_register_state(this->write_address());
  const uint16_t value = modbus::helpers::get_data<uint16_t>(data.data(), this->offset);
  {
    // publish_state() is deliberately outside the lock: it runs subscriber callbacks (API, web server,
    // automations), and any of them reaching write_state() would deadlock on this same non-recursive mutex.
    LockGuard guard(this->reg_->mutex);
    this->reg_->last_value = value;
    this->reg_->known = true;
  }
  const bool state = (value & this->bitmask) != 0;
  // Before the first command the hardware is the only evidence of what this switch last "commanded" (boot
  // restore, or a panel button pressed while we were not looking). Without seeding, request_resync() would
  // force a stale default over it.
  if (!this->has_desired_) {
    this->desired_ = state;
    this->has_desired_ = true;
  }
  this->publish_state(state);
  if (this->resync_pending_) {
    this->resync_pending_ = false;
    // Deferred to the next loop on purpose: every switch on this register parses the SAME response, and each
    // one resets last_value to it. Re-sending inline would let the next switch's merge drop this one's
    // optimistic update, so the queued frames would each carry a single bit and the last would undo the rest.
    // By the next loop all of them are parsed and last_value is stable, so the merges accumulate correctly.
    this->set_timeout(0, [this]() { this->write_state(this->desired_); });
  }
}

void BitModbusSwitch::dump_config() {
  LOG_SWITCH(TAG, "Bit Modbus Switch", this);
  ESP_LOGCONFIG(TAG, "  Address: 0x%04X, bitmask 0x%04X", this->write_address(), (unsigned) this->bitmask);
}

}  // namespace esphome::bit_modbus_switch
