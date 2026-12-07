#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "foccci_can_interface.h"
#include "kangoo_bms_mon.h"
#include "kangoo_charge_mode.h"
#include "src/foccci_can_interface.h"
#include "src/generic_can_frame.h"
#include "src/kangoo_bms_mon.h"
#include "src/kangoo_charge_mode.h"

/** Target voltage sent to FOCCCI. */
#define CCSBOX_MAX_VOLTAGE_V 400
#define CCSBOX_TARGET_VOLTAGE_V 395
#define CCSBOX_MAX_VOLTAGE_DEVIATION_V 10
#define CCSBOX_CHARGE_END_CURRENT_A 5
#define CCSBOX_CHARGE_MAX_CURRENT_A 120
#define CSSBOX_VOLTAGE_DEVIATION_DEBOUNCE_MS 1000U
#define CSSBOX_EVSE_STOP_DEBOUNCE_MS 1000U

enum ccsbox_state {
	CCSBOX_STATE_IDLE,
	CCSBOX_STATE_CHARGE,
	CCSBOX_STATE_TERMINATE
};

enum ccsbox_stop_reason {
	CCSBOX_STOP_REASON_NONE		       = 0U,
	CCSBOX_STOP_REASON_EMERGENCY	       = 1U,
	CCSBOX_STOP_REASON_OVERVOLT	       = 2U,
	CCSBOX_STOP_REASON_BATTFULL	       = 3U,
	CCSBOX_STOP_REASON_CONTACTOR_OPEN      = 4U,
	CCSBOX_STOP_REASON_EVSE_REACHED_TARGET = 5U,
	CCSBOX_STOP_REASON_EVSE_STOP	       = 6U
};

struct ccsbox_settings {
	float limit_temp_C;
	float max_power_kwt;

	bool emulate_charge;
};

struct ccsbox {
	struct ccsbox_settings settings;

	struct kangoo_bms_mon	  bmsmon;
	struct kangoo_charge_mode chgmode;
	struct fci		  foccci;

	/** If set to true, will filter onboard charger messages */
	bool filter_bcb_messages;

	float limit_current_by_temp_A;

	bool emergency_stop;

	uint8_t state;
	uint8_t stop_reason;

	uint32_t voltage_deviation_debounce_ms;
	uint32_t evse_stop_debounce_ms;
};

void ccsbox_init(struct ccsbox *self)
{
	memset(self, 0U, sizeof(struct ccsbox));

	kangoo_bms_mon_init(&self->bmsmon);
	kangoo_charge_mode_init(&self->chgmode);
	fci_init(&self->foccci);

	/* TEST PURPOSES ONLY */
	/* self->filter_bcb_messages = true; */
}

bool ccsbox_frame_is_filtered(struct ccsbox	       *self,
			      struct generic_can_frame *frame)
{
	bool filtered = false;

	if (!self->filter_bcb_messages) {
		filtered = false;
	} else if ((frame->id == 0x1C7) || (frame->id == 0x428) ||
		   (frame->id == 0x429) || (frame->id == 0x4F7) ||
		   (frame->id == 0x42F)) {
		filtered = true;
	}

	return filtered;
}

/** Limits current based on BMS temperature report
 * Algorithm: */
void _ccsbox_limit_current_by_temp(struct ccsbox *self, float *limit_current)
{
	if (!limit_current)
		return;

	float bms_temp_C = kangoo_bms_get_temp_C(&self->bmsmon);
	float difference = bms_temp_C - self->settings.limit_temp_C;

	/* If bms temp is bigger than the temp limit:
	 * - Drop current by 20% per each degree of celsius. */
	if (difference > 0.0F) {
		/* Dereference pointer to modify the actual value */
		*limit_current *= (1.0F - (difference / 5.0F));
	}

	/* Current can't be less than zero */
	if (*limit_current < 0.0F) {
		*limit_current = 0.0F;
	}
}

void ccsbox_put_input_frame(struct ccsbox	     *self,
			    struct generic_can_frame *frame)
{
	kangoo_bms_mon_put_input_frame(&self->bmsmon, frame);
	fci_put_input_frame(&self->foccci, frame);
}

bool ccsbox_get_output_frame(struct ccsbox	      *self,
			     struct generic_can_frame *frame)
{
	bool success = false;

	struct generic_can_frame *chgmfr;
	chgmfr = kangoo_charge_mode_get_can_frame(&self->chgmode);

	/* Pull frames from charge manager & foccci can interface */
	if (chgmfr) {
		*frame	= *chgmfr;
		success = true;
	} else if (fci_get_output_frame(&self->foccci, frame)) {
		success = true;
	} else {
	}

	return success;
}

void ccsbox_state_charge(struct ccsbox *self, const uint32_t delta_time_ms)
{
	(void)delta_time_ms; /* Unused */

	self->stop_reason = CCSBOX_STOP_REASON_NONE;

	float	batt_voltage_V = kangoo_bms_get_voltage_V(&self->bmsmon);
	float	batt_current_A = kangoo_bms_get_current_A(&self->bmsmon);
	float	evse_voltage_V = self->foccci.evse_present_voltage;
	float	evse_current_A = self->foccci.evse_current;
	uint8_t pev_state      = self->foccci.pev_state;

	/* Does evse actively delivers power? */
	bool power_delivery = ((pev_state == FCI_PEV_STATE_POWERDELIVERY) ||
			       (pev_state == FCI_PEV_STATE_CURRENTDEMAND));

	/* EVSE can't deviate from vehicle at certain point */
	bool voltage_deviation = (evse_voltage_V - batt_voltage_V) >=
				 CCSBOX_MAX_VOLTAGE_DEVIATION_V;

	/* True if evse has reached target voltage */
	bool evse_reached_target = (evse_voltage_V >= CCSBOX_TARGET_VOLTAGE_V);

	/* BMS can't go to sleep - terminate */
	if (kangoo_bms_is_sleep(&self->bmsmon) || self->emergency_stop) {
		self->state	  = CCSBOX_STATE_TERMINATE;
		self->stop_reason = CCSBOX_STOP_REASON_EMERGENCY;
	}

	/* Battery voltage can't exceed max voltage */
	if (batt_voltage_V >= CCSBOX_MAX_VOLTAGE_V) {
		self->state	  = CCSBOX_STATE_TERMINATE;
		self->stop_reason = CCSBOX_STOP_REASON_OVERVOLT;
	}

	/* Battery is charged at this point */
	if (batt_voltage_V >= CCSBOX_TARGET_VOLTAGE_V &&
	    batt_current_A <= CCSBOX_CHARGE_END_CURRENT_A) {
		self->state	  = CCSBOX_STATE_TERMINATE;
		self->stop_reason = CCSBOX_STOP_REASON_BATTFULL;
	}

	/* Evse voltage can't exceed vehicle voltage while
	 * providing zero current, which means contactor is open. */
	if (power_delivery && voltage_deviation &&
	    (evse_current_A <= CCSBOX_CHARGE_END_CURRENT_A)) {
		self->voltage_deviation_debounce_ms += delta_time_ms;
	} else {
		self->voltage_deviation_debounce_ms = 0U;
	}

	if (self->voltage_deviation_debounce_ms >=
	    CSSBOX_VOLTAGE_DEVIATION_DEBOUNCE_MS) {
		self->state	  = CCSBOX_STATE_TERMINATE;
		self->stop_reason = CCSBOX_STOP_REASON_CONTACTOR_OPEN;
	}

	/* If evse reaches target voltage - stop charging */
	if (power_delivery && evse_reached_target &&
	    (evse_current_A <= CCSBOX_CHARGE_END_CURRENT_A)) {
		self->evse_stop_debounce_ms += delta_time_ms;
	} else {
		self->evse_stop_debounce_ms = 0U;
	}

	if (self->evse_stop_debounce_ms >= CSSBOX_EVSE_STOP_DEBOUNCE_MS) {
		self->state	  = CCSBOX_STATE_TERMINATE;
		self->stop_reason = CCSBOX_STOP_REASON_EVSE_REACHED_TARGET;
	}

	/* We can't keep going if PEV stopped */
	if ((pev_state == FCI_PEV_STATE_END) ||
	    (pev_state == FCI_PEV_STATE_OFF)) {
		self->state	  = CCSBOX_STATE_TERMINATE;
		self->stop_reason = CCSBOX_STOP_REASON_EVSE_STOP;
	}

	self->foccci.batt_currq_A = self->limit_current_by_temp_A;
}

void ccsbox_box_update(struct ccsbox *self, const uint32_t delta_time_ms)
{
	float limit_current = 0;

	enum kangoo_bms_mon_event bms_event =
	    kangoo_bms_mon_update(&self->bmsmon, delta_time_ms);
	enum kangoo_charge_mode_event charge_mode_event =
	    kangoo_charge_mode_update(&self->chgmode, delta_time_ms);
	fci_step(&self->foccci, delta_time_ms);

	/* LIMITS */
	float max_input_kwt = kangoo_bms_get_max_input_kwt(&self->bmsmon);
	float voltage	    = kangoo_bms_get_voltage_V(&self->bmsmon);

	/* 1. Cap power to maximum allowed limit */
	if (max_input_kwt > self->settings.max_power_kwt) {
		max_input_kwt = self->settings.max_power_kwt;
	}

	/* 2. Calculate target current safely */
	if (voltage > 0.0f) {
		limit_current = (1000.0f * max_input_kwt) / voltage;
	} else {
		limit_current = 0.0f;
	}

	/* 3. Cap current to maximum hardware/configuration limit */
	if (limit_current > CCSBOX_CHARGE_MAX_CURRENT_A) {
		limit_current = CCSBOX_CHARGE_MAX_CURRENT_A;
	}

	_ccsbox_limit_current_by_temp(self, &limit_current);

	self->limit_current_by_temp_A = limit_current;

	if ((int)bms_event > 0) {
		printf("BMS_MON_EVENT:     %i\n", (int)bms_event);
	}

	if ((int)charge_mode_event > 0) {
		printf("CHARGE_MODE_EVENT: %i\n", (int)charge_mode_event);
	}

	if (kangoo_bms_is_awake(&self->bmsmon)) {
		self->foccci.batt_volt_V =
		    kangoo_bms_get_voltage_V(&self->bmsmon);
		self->foccci.batt_soc_pct =
		    kangoo_bms_get_soc_PCT(&self->bmsmon);
		self->foccci.batt_target_voltage_V = CCSBOX_TARGET_VOLTAGE_V;
	}

	switch (self->state) {
	default:
	case CCSBOX_STATE_IDLE:
		/* Always reset debounce timers */
		self->voltage_deviation_debounce_ms = 0U;
		self->evse_stop_debounce_ms	    = 0U;

		/* Don't start charging if bms is sleeping or
		 * ignition is ON. */
		if (kangoo_bms_is_sleep(&self->bmsmon) /*||
		    kangoo_evc_ignition_is_on(&self->bmsmon) */) {
			break;
		}

		self->foccci.batt_flags |= FCI_BATT_FLAG_CHARGE_ALLOWED;

		if ((self->foccci.pev_state >= FCI_PEV_STATE_CONNECTED) &&
		    (self->foccci.pev_state <
		     FCI_PEV_STATE_CONTACTORSCLOSED)) {
			/* Continue */
		} else {
			break; /* Exit if not connected */
		}

		/* if (self->settings.emulate_charge) { */
		kangoo_charge_mode_start(&self->chgmode);
		self->filter_bcb_messages = true;
		/* } */

		self->state = CCSBOX_STATE_CHARGE;

		break;

	case CCSBOX_STATE_CHARGE: {
		ccsbox_state_charge(self, delta_time_ms);
		break;
	}

	case CCSBOX_STATE_TERMINATE:
		/* Inform CCS station we don't want to charge anymore */
		self->foccci.batt_flags	  &= ~FCI_BATT_FLAG_CHARGE_ALLOWED;
		self->foccci.batt_currq_A  = 0U;

		/* Wait CCS end charging */
		if (!(self->foccci.pev_state == FCI_PEV_STATE_END ||
		      self->foccci.pev_state == FCI_PEV_STATE_OFF)) {
			break;
		}

		/* Stop charge mode if we're in it */
		if (!kangoo_charge_mode_is_stopped(&self->chgmode)) {
			kangoo_charge_mode_stop(&self->chgmode);
			break;
		}

		self->emergency_stop	  = false;
		self->filter_bcb_messages = false;
		self->state		  = CCSBOX_STATE_IDLE;

		break;
	}
}
