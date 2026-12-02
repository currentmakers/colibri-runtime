"""io_aiv -- dual analog-input module (ADS1115 16-bit ADC, 0-10V range).

Driver contract, from colibri-drivers/io_aiv/{aiv.c,aiv-calibration.h}
(a separate repo from this one -- not vendored here):

  - calibration_t (128-byte calibration_data blob): float k[4]; float m[4];
    packed as "<8f" (k[0..3] then m[0..3]). Index is the ADS1115's
    single-ended MUX channel: 0=AIN0, 1=AIN1, 2=AIN2, 3=AIN3. On this board
    that's 0=+3.3V reference, 1=GND reference, 2=Input 2, 3=Input 1.
  - MEASURED_VALUE event: the driver round-robins through raw channels
    0..3 and publishes each as event.parameter = 4-channel, i.e. published
    parameter 1,2,3,4 = Input1, Input2, GND, +3.3V respectively. This
    module only calibrates the two real inputs -- parameter 1 (Input1,
    raw index 3) and parameter 2 (Input2, raw index 2); GND/+3.3V are left
    at identity (see _step_identity) as diagnostic references, not
    calibrated here.
  - event.value carries the reading as a raw 32-bit float bit pattern in
    its low 4 bytes, same convention as io_aqv's OUTPUT event (see that
    module's docstring) -- read back here with wait_event() instead of
    publish(), since it's the driver, not us, that produces the value.
  - As shipped, read_adc() never reconfigured the ADS1115's MUX register
    per channel, so all 4 "channels" read the same physical pin. Fixed in
    aiv.c (uncommitted in colibri-drivers as of this writing) by
    pipelining the MUX switch one tick ahead of the read it's for, so the
    new selection has a full inter-tick period (well over the ~7.8ms
    conversion time at 128 SPS) to settle before it's read.

Calibration setup: io_aqv (already calibrated, in a separate slot) drives
its two outputs, each wired by an external cable to one io_aiv input
(AQV out1 -> AIV in1, out2 -> in2). AQV's own calibration tolerance
(+-0.05V, see io_aqv/module.py) is far looser than AIV's target accuracy,
so AQV's *nominal* setpoint isn't trustworthy as ground truth here -- each
point is instead read back with the DMM, and that measured value (not the
requested setpoint) is what AIV's k/m get fit against.

Two-point linear fit per channel (k, m in "volts per raw ADC count" terms):
identity calibration (k=1, m=0) is written first so that MEASURED_VALUE,
still passed through output = raw*k + m, echoes the raw ADC count
unchanged -- avoiding any separate "give me the raw count" API. With that
loaded, two points (CAL_HIGH_VOLT, CAL_LOW_VOLT) are set on the AQV side,
each read back as (raw count, DMM-measured actual volts), and k/m are
solved directly from those two (raw, volts) pairs -- one linear equation,
two unknowns, no search/trim loop needed (unlike io_aqv, where m is fixed
at 0 and only k needs fitting).

Each channel is calibrated end-to-end (fit -> validate) before moving to
the next, matching io_aqv's rationale: the DMM has to be physically moved
between the two test points, so interleaving would mean moving it back
and forth an extra time.

Every DMM reading (at both calibration points and each validation point)
is a trimmed mean of DMM_SAMPLES samples: sort, drop the highest and
lowest, average what's left -- filters one-off noise spikes without
needing a real statistical model.
"""

from __future__ import annotations

import argparse
import struct
import time
from time import sleep

from io_aqv.aqv import set_aqv_output
from calibrate_lib.module_base import Ctx, IOModule, Step, StepResult, ValidationResult

# COLIBRI_EVENT_TYPE_MEASURED_VALUE, from include/colibri-sdk/colibri-events.h
EVENT_TYPE_MEASURED_VALUE = 0x06

# AIV input channel (== MEASURED_VALUE event.parameter == AQV output channel
# wired to it) -> index into calibration_t.k[]/m[] (the ADS1115's raw,
# 0-indexed single-ended MUX channel). See module docstring for the full map.
RAW_INDEX = {1: 3, 2: 2}

# The two points k/m are fit against. Chosen to land the post-divider ADC
# input (nominal/4, since the 0-10V input is divided down to 0-2.5V) well
# inside the ADS1115's usable range without hugging either rail: 8V -> 2V,
# 0.5V -> 0.125V.
CAL_HIGH_VOLT = 8.0
CAL_LOW_VOLT = 0

# Points checked (and reported on) during validation: every 1V step, full range.
VALIDATION_VOLTS = tuple(range(0, 11))

SETTLE_SECONDS = 3

# 0.01% of the 10V full-scale range.
TOLERANCE_VOLTS = 0.001

DMM_SAMPLES = 5
DMM_TRIM = 1  # dropped from each end (highest, lowest) before averaging

CAL_FMT = "<8f"  # k[0..3], m[0..3] -- matches calibration_t


def _aqv_slot(args: argparse.Namespace) -> int:
    return args.aqv_slot


def _wire_value_to_float(value: int) -> float:
    return struct.unpack("<f", struct.pack("<I", value & 0xFFFFFFFF))[0]


class AivModule(IOModule):
    module_id = "io_aiv"

    def __init__(self, args: argparse.Namespace):
        super().__init__(args)
        # Running k/m per raw ADS1115 channel (index 0=AIN0..3=AIN3) --
        # starts at identity, updated as each input channel's fit step
        # runs. Read by pack_calibration_data() and report_fields() so the
        # final (redundant, harmless) write/report pass at the end of the
        # sequence reflects what's actually in EEPROM.
        self._k = [1.0, 1.0, 1.0, 1.0]
        self._m = [0.0, 0.0, 0.0, 0.0]

    @classmethod
    def add_arguments(cls, parser: argparse.ArgumentParser) -> None:
        parser.add_argument("--aqv-slot", type=int, required=True,
                             help="slot holding the already-calibrated io_aqv module used as the "
                                  "voltage reference source (out1/out2 cabled to this module's in1/in2)")

    def steps(self) -> list[Step]:
        result = [self._step_identity()]
        for channel in (1, 2):
            result.append(self._step_calibrate_channel(channel))
            result.append(self._step_validate_channel(channel))
        return result

    def _pack(self) -> bytes:
        return struct.pack(CAL_FMT, *self._k, *self._m)

    def _dmm_trimmed_mean(self, ctx: Ctx) -> float:
        samples = sorted(ctx.dmm.measure("VOLT:DC") for _ in range(DMM_SAMPLES))
        kept = samples[DMM_TRIM:len(samples) - DMM_TRIM]
        return sum(kept) / len(kept)

    def _step_identity(self) -> Step:
        def run(ctx: Ctx) -> StepResult:
            self._k = [1.0, 1.0, 1.0, 1.0]
            self._m = [0.0, 0.0, 0.0, 0.0]
            ctx.firmware.write_calibration_data(ctx.slot, self._pack())
            sleep(0.1)
            ctx.firmware.rescan_slot(ctx.slot)
            return StepResult("identity_calibration", True, data={"k": list(self._k), "m": list(self._m)})

        return Step(
            id="identity_calibration",
            title="Write identity calibration (k=1.0, m=0.0) to all 4 channels",
            run=run,
            instructions="Puts the ADC in a known state where MEASURED_VALUE reports raw counts "
                          "unchanged, so each channel's fit can be computed from them.",
        )

    def _step_calibrate_channel(self, channel: int) -> Step:
        step_id = f"channel{channel}_calibrate"
        raw_index = RAW_INDEX[channel]
        aqv_slot = _aqv_slot(self.args)

        def run(ctx: Ctx) -> StepResult:
            points = []
            for volts in (CAL_HIGH_VOLT, CAL_LOW_VOLT):
                set_aqv_output(ctx.firmware, aqv_slot, channel, volts)
                time.sleep(SETTLE_SECONDS)
                actual = self._dmm_trimmed_mean(ctx)
                raw_wire = ctx.firmware.wait_event(ctx.slot, EVENT_TYPE_MEASURED_VALUE, channel)
                raw_count = _wire_value_to_float(raw_wire)
                print(f"  {volts:g}V setpoint -> DMM {actual:.5f}V, raw={raw_count:.1f} counts")
                points.append((raw_count, actual))

            (raw_hi, v_hi), (raw_lo, v_lo) = points
            if raw_hi == raw_lo:
                return StepResult(step_id, False,
                                   note=f"raw ADC count identical ({raw_hi:.1f}) at both calibration "
                                        f"points -- check the cable from AQV out{channel} to AIV in{channel}")

            k = (v_hi - v_lo) / (raw_hi - raw_lo)
            m = v_lo - k * raw_lo
            self._k[raw_index] = k
            self._m[raw_index] = m
            ctx.firmware.write_calibration_data(ctx.slot, self._pack())
            sleep(0.1)
            ctx.firmware.rescan_slot(ctx.slot)

            print(f"Channel {channel}: k={k:.6f}, m={m:.6f}")
            return StepResult(step_id, True, data={"k": k, "m": m, "raw_hi": raw_hi, "raw_lo": raw_lo,
                                                     "v_hi": v_hi, "v_lo": v_lo})

        return Step(
            id=step_id,
            title=f"Channel {channel}: fit k/m at {CAL_HIGH_VOLT:g}V and {CAL_LOW_VOLT:g}V",
            run=run,
            instructions=f"Connect the DMM (DC volts) to AQV output {channel} / AIV input {channel} "
                          f"(same node via the external cable). Leave it connected through validation.",
        )

    def _step_validate_channel(self, channel: int) -> Step:
        step_id = f"channel{channel}_validate"
        aqv_slot = _aqv_slot(self.args)

        def run(ctx: Ctx) -> StepResult:
            points = {}
            problems = []
            for nominal in VALIDATION_VOLTS:
                set_aqv_output(ctx.firmware, aqv_slot, channel, float(nominal))
                time.sleep(SETTLE_SECONDS)
                actual = self._dmm_trimmed_mean(ctx)
                raw_wire = ctx.firmware.wait_event(ctx.slot, EVENT_TYPE_MEASURED_VALUE, channel)
                reported = _wire_value_to_float(raw_wire)
                error = abs(reported - actual)
                points[nominal] = {"actual": actual, "reported": reported, "error": error}
                print(f"Validate ch{channel}@{nominal}V: DMM {actual:.5f}V, AIV {reported:.5f}V "
                      f"(error {error * 1000:.3f}mV)")
                if error > TOLERANCE_VOLTS:
                    problems.append(f"{nominal}V: error {error * 1000:.3f}mV > {TOLERANCE_VOLTS * 1000:.3f}mV")
            ok = not problems
            accuracy = ", ".join(f"{v}V err={points[v]['error'] * 1000:.3f}mV" for v in VALIDATION_VOLTS)
            note = accuracy if ok else f"{accuracy} -- OUT OF TOLERANCE ({TOLERANCE_VOLTS * 1000:g}mV): " \
                                        + "; ".join(problems)
            return StepResult(step_id, ok, data=points, note=note)

        return Step(
            id=step_id,
            title=f"Channel {channel}: validate (0-10V, 1V steps)",
            run=run,
            instructions=f"Keep the DMM on AQV output {channel} / AIV input {channel} to validate before moving on.",
        )

    def pack_calibration_data(self, results: dict[str, StepResult]) -> bytes:
        # Coefficients are already written to EEPROM by each channel's fit
        # step; this (called once more by tui.py at the end of the
        # sequence) just re-packs the same, final values.
        return self._pack()

    def validate(self, ctx: Ctx, results: dict[str, StepResult]) -> ValidationResult:
        # Per-channel validation already ran (and required the DMM probe to
        # still be on that channel) inside each channelN_validate step --
        # don't re-measure here, just fold those results together.
        ok = True
        summaries = []
        for channel in (1, 2):
            result = results.get(f"channel{channel}_validate")
            if result is None:
                ok = False
                summaries.append(f"ch{channel}: not run")
                continue
            ok = ok and result.ok
            summaries.append(f"ch{channel}: {result.note}")
        return ValidationResult(ok, "; ".join(summaries))

    def report_fields(self, results: dict[str, StepResult]) -> dict:
        fields = {}
        for channel in (1, 2):
            raw_index = RAW_INDEX[channel]
            fields[f"ch{channel}_k"] = self._k[raw_index]
            fields[f"ch{channel}_m"] = self._m[raw_index]
            result = results.get(f"channel{channel}_validate")
            if not result:
                continue
            for volt, point in result.data.items():
                fields[f"ch{channel}_{volt}V_error_mV"] = round(point["error"] * 1000, 3)
        return fields
