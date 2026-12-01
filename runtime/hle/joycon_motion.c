// Dual Joy-Con sensors for the game's native Switch motion APIs.
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../joycon_motion.h"
#include "../ui/menu.h"

enum {
    HISTORY = 17, FULL_KEY_STYLE = 1, JOY_DUAL_STYLE = 4, JOY_LEFT_STYLE = 8, JOY_RIGHT_STYLE = 16,
    JOY_DUAL_HANDLE = 5, INACTIVE_MOTION_HANDLE = 0xfe, INACTIVE_SIDE = 2,
};
static const float turn = 6.28318530718f;

typedef struct {
    int64_t delta_ns, sampling;
    float acceleration[3], angular_velocity[3], angle[3], direction[3][3];
    uint32_t attributes, reserved;
} SixAxisSample;

_Static_assert(sizeof(SixAxisSample) == 0x60, "SDK six-axis sample size");
_Static_assert(offsetof(SixAxisSample, attributes) == 0x58, "SDK six-axis sample layout");

typedef struct {
    float accel[3], angle[3], q[4]; // unit quaternion, controller to world
    bool have_accel, started, fusion;
    uint32_t drift_mode;
    float fusion_power, fusion_range;
    uint64_t timestamp_ns;
    int64_t sampling, traced_guest_sampling;
    unsigned head, count;
    SixAxisSample history[HISTORY];
} JoyConMotion;

static pthread_mutex_t motion_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic SDL_JoystickID motion_device;
static JoyConMotion hands[3];

static const SDL_SensorType sensors[] = {
    SDL_SENSOR_ACCEL_L, SDL_SENSOR_GYRO_L, SDL_SENSOR_ACCEL_R, SDL_SENSOR_GYRO_R,
};

static SDL_Joystick *fixture_joystick;
static SDL_JoystickID fixture_id;
static bool fixture_swing;

static bool SDLCALL fixture_enable_sensors(void *arg, bool enabled) {
    (void)arg;
    (void)enabled;
    return true;
}

void joycon_motion_fixture_open(void) {
    if (fixture_joystick || !getenv("ROSE_VIRTUAL_JOYCON")) return;
    fixture_swing = getenv("ROSE_VIRTUAL_SWING") != NULL;
    SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1", SDL_HINT_OVERRIDE);
    SDL_VirtualJoystickSensorDesc sensor_desc[] = {
        {SDL_SENSOR_ACCEL_L, 60}, {SDL_SENSOR_GYRO_L, 60},
        {SDL_SENSOR_ACCEL_R, 60}, {SDL_SENSOR_GYRO_R, 60},
    };
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.name = "Virtual Joy-Con pair";
    desc.naxes = 6;
    desc.nbuttons = 12;
    desc.nsensors = SDL_arraysize(sensor_desc);
    desc.sensors = sensor_desc;
    desc.SetSensorsEnabled = fixture_enable_sensors;

    SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    if (id) {
        char guid[33], mapping[256];
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof guid);
        snprintf(mapping, sizeof mapping, "%s,Virtual Joy-Con pair,a:b0,b:b1,leftx:a0,lefty:a1,type:%s,",
                 guid, SDL_GetGamepadStringForType(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR));
        if (SDL_AddGamepadMapping(mapping) >= 0) fixture_joystick = SDL_OpenJoystick(id);
        if (fixture_joystick) {
            fixture_id = id;
            LOG("[motion] attached SDL virtual Joy-Con pair\n");
            return;
        }
        LOG("[motion] virtual Joy-Con could not be opened: %s\n", SDL_GetError());
        SDL_DetachVirtualJoystick(id);
    } else {
        LOG("[motion] virtual Joy-Con could not be attached: %s\n", SDL_GetError());
    }
}

void joycon_motion_fixture_frame(uint64_t frame, bool guarding) {
    if (!fixture_joystick) return;
    uint64_t now = SDL_GetTicksNS();
    uint64_t phase = frame % 240;
    const float gravity[3] = {0, SDL_STANDARD_GRAVITY, 0};
    const float left[3] = {phase >= 60 && phase < 68 ? 2.0f : 0.0f, 0, 0};
    float right[3] = {phase >= 180 && phase < 188 ? -3.0f : 0.0f, 0, 0};
    float right_accel[3] = {0, SDL_STANDARD_GRAVITY, 0};
    if (fixture_swing && frame >= 1540) {
        unsigned stroke = (unsigned)((frame - 1540) % 150);
        if (guarding) stroke = (unsigned)(frame % 41) + 26;
        float direction = guarding ? -1.0f : 1.0f;
        bool forward = stroke >= 32 && stroke < 44;
        bool brake = stroke >= 44 && stroke < 50;
        const float speed = direction * (forward ? 11.0f : brake ? -5.0f : 0.0f);
        const float acceleration = direction * (forward ? 20.0f : brake ? -12.0f : 0.0f);
        right[0] = -speed * 0.45f;
        right[1] = speed;
        right[2] = -speed * 0.45f;
        right_accel[0] = acceleration;
        right_accel[2] = -acceleration * 0.75f;
    }
    SDL_SendJoystickVirtualSensorData(fixture_joystick, SDL_SENSOR_ACCEL_L, now, gravity, 3);
    SDL_SendJoystickVirtualSensorData(fixture_joystick, SDL_SENSOR_ACCEL_R, now, right_accel, 3);
    SDL_SendJoystickVirtualSensorData(fixture_joystick, SDL_SENSOR_GYRO_L, now, left, 3);
    SDL_SendJoystickVirtualSensorData(fixture_joystick, SDL_SENSOR_GYRO_R, now, right, 3);
}

bool joycon_motion_fixture_event(const SDL_Event *event) {
    if (!fixture_id) return false;
    switch (event->type) {
    case SDL_EVENT_GAMEPAD_ADDED: return event->gdevice.which == fixture_id;
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE: return event->gsensor.which == fixture_id;
    default: return false;
    }
}

static void reset_fusion_parameters(JoyConMotion *hand) {
    hand->fusion_power = 0.03f;
    hand->fusion_range = 0.4f;
}

static void clear_hands(void) {
    memset(hands, 0, sizeof hands);
    for (unsigned i = 0; i < SDL_arraysize(hands); i++) {
        hands[i].q[0] = 1.0f;
        hands[i].fusion = true;
        reset_fusion_parameters(&hands[i]);
    }
}

RT_ON_RESET(joycon_motion_reset) {
    pthread_mutex_lock(&motion_lock);
    clear_hands();
    pthread_mutex_unlock(&motion_lock);
}

void joycon_motion_select(SDL_Gamepad *gamepad) {
    SDL_JoystickID previous = motion_device;
    if (previous && gamepad && SDL_GetGamepadID(gamepad) == previous) return;
    SDL_Gamepad *old = previous ? SDL_GetGamepadFromID(previous) : NULL;
    if (old) {
        for (unsigned i = 0; i < SDL_arraysize(sensors); i++)
            SDL_SetGamepadSensorEnabled(old, sensors[i], false);
    }
    SDL_JoystickID next = 0;
    if (gamepad && SDL_GetGamepadType(gamepad) == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR) {
        size_t enabled = 0;
        for (; enabled < SDL_arraysize(sensors); enabled++) {
            if (!SDL_GamepadHasSensor(gamepad, sensors[enabled]) ||
                !SDL_SetGamepadSensorEnabled(gamepad, sensors[enabled], true))
                break;
        }
        if (enabled == SDL_arraysize(sensors)) {
            next = SDL_GetGamepadID(gamepad);
            LOG("[input] Joy-Con pair: both six-axis sensors enabled\n");
        } else {
            while (enabled) SDL_SetGamepadSensorEnabled(gamepad, sensors[--enabled], false);
            LOG("[input] Joy-Con pair: separate left/right sensors unavailable\n");
        }
    }
    pthread_mutex_lock(&motion_lock);
    motion_device = next;
    clear_hands();
    pthread_mutex_unlock(&motion_lock);
}

bool joycon_motion_active(void) {
    return motion_device != 0;
}

static void normalize_quaternion(float q[4]) {
    float scale = 1.0f / sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    for (int i = 0; i < 4; i++) q[i] *= scale;
}

static void update_acceleration(JoyConMotion *hand, const float v[3]) {
    // SDL's axes and units differ from the native Switch SDK's.
    float *a = hand->accel;
    a[0] = -v[0] / SDL_STANDARD_GRAVITY;
    a[1] =  v[2] / SDL_STANDARD_GRAVITY;
    a[2] = -v[1] / SDL_STANDARD_GRAVITY;
    if (hand->have_accel) return;
    hand->have_accel = true;
    float length = sqrtf(a[0]*a[0] + a[1]*a[1] + a[2]*a[2]);
    if (length < 0.85f || length > 1.15f) return;
    // Set initial pitch and roll from gravity, so a tilted grip starts in its actual pose.
    float *q = hand->q;
    q[0] = 1.0f - a[2] / length;
    q[1] = -a[1] / length;
    q[2] = a[0] / length;
    if (q[0] < 0.0001f) q[1] = 1.0f;
    normalize_quaternion(q);
}

static void integrate(JoyConMotion *hand, const float gyro[3], float dt) {
    float *q = hand->q;
    const float a = q[0], b = q[1], c = q[2], d = q[3];
    float rate[3] = {gyro[0], gyro[1], gyro[2]};
    const float *v = hand->accel;
    float length = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    float gravity_band = 0.375f * hand->fusion_range;
    if (hand->fusion && gravity_band > 0 && fabsf(length - 1) < gravity_band) {
        // Compare the measured gravity to the world-down vector in controller coordinates.
        float gx = 2.0f * (a*c - b*d), gy = -2.0f * (a*b + c*d);
        float gz = 2.0f * (b*b + c*c) - 1.0f;
        float correction = (2.0f / 0.03f) * hand->fusion_power / length;
        rate[0] += correction * (v[1]*gz - v[2]*gy);
        rate[1] += correction * (v[2]*gx - v[0]*gz);
        rate[2] += correction * (v[0]*gy - v[1]*gx);
    }
    float x = rate[0] * dt * 0.5f, y = rate[1] * dt * 0.5f, z = rate[2] * dt * 0.5f;
    q[0] += -b*x - c*y - d*z;
    q[1] +=  a*x + c*z - d*y;
    q[2] +=  a*y + d*x - b*z;
    q[3] +=  a*z + b*y - c*x;
    normalize_quaternion(q);
    for (int i = 0; i < 3; i++) hand->angle[i] += gyro[i] * dt / turn;
}

static void push_sample(JoyConMotion *hand, const float gyro[3], uint64_t timestamp_ns) {
    uint64_t previous = hand->timestamp_ns;
    if (previous && timestamp_ns <= previous) return;
    uint64_t delta = previous ? timestamp_ns - previous : 0;
    hand->timestamp_ns = timestamp_ns;
    if (!hand->have_accel) return;
    if (delta && delta < 100000000) integrate(hand, gyro, (float)delta * 1.0e-9f);
    if (!hand->started) return;

    float a = hand->q[0], b = hand->q[1], c = hand->q[2], d = hand->q[3];
    // The SDK stores the three controller axes in world space, one per row.
    SixAxisSample sample = {
        .delta_ns = delta && delta < 100000000 ? (int64_t)delta : 5000000,
        .sampling = ++hand->sampling,
        .angular_velocity = {gyro[0] / turn, gyro[1] / turn, gyro[2] / turn},
        .direction = {
            {1 - 2*(c*c + d*d), 2*(b*c + a*d), 2*(b*d - a*c)},
            {2*(b*c - a*d), 1 - 2*(b*b + d*d), 2*(c*d + a*b)},
            {2*(b*d + a*c), 2*(c*d - a*b), 1 - 2*(b*b + c*c)},
        },
        .attributes = 1,
    };
    memcpy(sample.acceleration, hand->accel, sizeof sample.acceleration);
    memcpy(sample.angle, hand->angle, sizeof sample.angle);
    hand->history[hand->head] = sample;
    hand->head = (hand->head + 1) % HISTORY;
    if (hand->count < HISTORY) hand->count++;
}

void joycon_motion_event(const SDL_GamepadSensorEvent *event) {
    int sensor = -1;
    for (unsigned i = 0; i < SDL_arraysize(sensors); i++)
        if (event->sensor == sensors[i]) sensor = (int)i;
    if (sensor < 0 || !isfinite(event->data[0]) || !isfinite(event->data[1]) || !isfinite(event->data[2]))
        return;
    bool blocked = menu_input_captured();
    pthread_mutex_lock(&motion_lock);
    if (event->which == motion_device && motion_device) {
        JoyConMotion *hand = &hands[sensor / 2];
        const float *v = event->data;
        if (blocked) {
            hand->timestamp_ns = 0;
            hand->count = 0;
        } else if (sensor % 2 == 0) {
            update_acceleration(hand, v);
        } else {
            float gyro[3] = {v[0], -v[2], v[1]};
            int64_t previous = hand->sampling;
            push_sample(hand, gyro, event->sensor_timestamp ? event->sensor_timestamp : event->timestamp);
            if (!previous && hand->sampling == 1 && getenv("ROSE_TRACE_MOTION"))
                LOG("[motion] %s first sample accel %.3f %.3f %.3f g, gyro %.3f %.3f %.3f rad/s\n",
                    sensor < 2 ? "left" : "right", hand->accel[0], hand->accel[1], hand->accel[2],
                    gyro[0], gyro[1], gyro[2]);
        }
    }
    pthread_mutex_unlock(&motion_lock);
}

#define SIX_HANDLES "_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE"
#define SIX_START "_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE"
#define SIX_STOP "_ZN2nn3hid17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE"
#define SIX_STATES "_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE"
#define SIX_STATE "_ZN2nn3hid21GetSixAxisSensorStateEPNS0_18SixAxisSensorStateERKNS0_19SixAxisSensorHandleE"
#define SIX_AT_REST "_ZN2nn3hid21IsSixAxisSensorAtRestERKNS0_19SixAxisSensorHandleE"
#define SIX_SET_DRIFT "_ZN2nn3hid25SetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleERKNS0_22GyroscopeZeroDriftModeE"
#define SIX_GET_DRIFT "_ZN2nn3hid25GetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleE"
#define SIX_SET_FUSION "_ZN2nn3hid25EnableSixAxisSensorFusionERKNS0_19SixAxisSensorHandleEb"
#define SIX_GET_FUSION "_ZN2nn3hid28IsSixAxisSensorFusionEnabledERKNS0_19SixAxisSensorHandleE"
#define SIX_SET_PARAMETERS "_ZN2nn3hid32SetSixAxisSensorFusionParametersERKNS0_19SixAxisSensorHandleEff"
#define SIX_GET_PARAMETERS "_ZN2nn3hid32GetSixAxisSensorFusionParametersEPfS1_RKNS0_19SixAxisSensorHandleE"
#define SIX_RESET_PARAMETERS "_ZN2nn3hid34ResetSixAxisSensorFusionParametersERKNS0_19SixAxisSensorHandleE"
#define SIX_FIRMWARE "_ZN2nn3hid41IsFirmwareUpdateAvailableForSixAxisSensorERKNS0_19SixAxisSensorHandleE"

static int dual_side(uint32_t handle) {
    if (handle == INACTIVE_MOTION_HANDLE) return INACTIVE_SIDE;
    unsigned side = (handle >> 16) & 0xff;
    return (handle & 0xffff) == JOY_DUAL_HANDLE && side < 2 ? (int)side : -1;
}

static int side_from_ref(uint64_t ref) {
    return ref ? dual_side(LD32(ref)) : -1;
}

HLE_FUNC(SIX_HANDLES, hid_motion_handles) {
    const uint32_t *player = (const uint32_t *)(uintptr_t)c->x[2];
    uint32_t style = (uint32_t)c->x[3];
    bool dual = joycon_motion_active() &&
        (style == JOY_DUAL_STYLE || style == JOY_LEFT_STYLE || style == JOY_RIGHT_STYLE);
    if (!player || *player != 0 || (!dual && style != FULL_KEY_STYLE)) {
        guest_call(c, guest_sym(SIX_HANDLES));
        return;
    }
    uint32_t *handles = (uint32_t *)(uintptr_t)c->x[0];
    int count = (int)c->x[1];
    int supported = style == JOY_DUAL_STYLE ? 2 : 1;
    if (count > supported) count = supported;
    if (!handles || count < 0) count = 0;
    unsigned first = style == JOY_RIGHT_STYLE ? 1 : 0;
    for (int i = 0; i < count; i++) {
        handles[i] = dual ? (JOY_DUAL_HANDLE | ((first + i) << 16)) : INACTIVE_MOTION_HANDLE;
    }
    c->x[0] = count;
}

static void set_motion_started(Cpu *c, bool started) {
    int side = side_from_ref(c->x[0]);
    if (side < 0) {
        guest_call(c, guest_sym(started ? SIX_START : SIX_STOP));
        return;
    }
    pthread_mutex_lock(&motion_lock);
    hands[side].started = started;
    hands[side].head = hands[side].count = 0;
    pthread_mutex_unlock(&motion_lock);
    if (getenv("ROSE_TRACE_MOTION")) {
        const char *name = side == INACTIVE_SIDE ? "neutral" : (side ? "right" : "left");
        LOG("[motion] %s sensor %s\n", name, started ? "started" : "stopped");
    }
}

HLE_FUNC(SIX_START, hid_motion_start) { set_motion_started(c, true); }
HLE_FUNC(SIX_STOP, hid_motion_stop) { set_motion_started(c, false); }

static int copy_motion_states(int side, SixAxisSample *out, int count) {
    bool blocked = menu_input_captured();
    pthread_mutex_lock(&motion_lock);
    const JoyConMotion *hand = &hands[side];
    if (!motion_device || !out || count < 0 || blocked) count = 0;
    if (count > (int)hand->count) count = (int)hand->count;
    for (int i = 0; i < count; i++)
        out[i] = hand->history[(hand->head + HISTORY - 1 - (unsigned)i) % HISTORY];
    pthread_mutex_unlock(&motion_lock);
    return count;
}

static void trace_guest_motion(Cpu *c, int side, const SixAxisSample *sample) {
    if (side == INACTIVE_SIDE || !getenv("ROSE_TRACE_MOTION")) return;
    const float *rate = sample->angular_velocity;
    float magnitude = fabsf(rate[0]) + fabsf(rate[1]) + fabsf(rate[2]);
    if (magnitude < 0.05f) return;
    pthread_mutex_lock(&motion_lock);
    int64_t previous = hands[side].traced_guest_sampling;
    bool trace = !previous || sample->sampling - previous >= 48;
    if (trace) hands[side].traced_guest_sampling = sample->sampling;
    pthread_mutex_unlock(&motion_lock);
    if (trace)
        LOG("[motion] guest read %s sample=%lld gyro=%.5f,%.5f,%.5f turns/s lr=%llx accel=%.3f,%.3f,%.3f g\n",
            side == 0 ? "left" : "right", (long long)sample->sampling, rate[0], rate[1], rate[2], c->x[30],
            sample->acceleration[0], sample->acceleration[1], sample->acceleration[2]);
}

HLE_FUNC(SIX_STATES, hid_motion_states) {
    int side = side_from_ref(c->x[2]);
    if (side < 0) { guest_call(c, guest_sym(SIX_STATES)); return; }
    SixAxisSample *out = (SixAxisSample *)(uintptr_t)c->x[0];
    c->x[0] = copy_motion_states(side, out, (int)c->x[1]);
    if (c->x[0]) trace_guest_motion(c, side, out);
}

HLE_FUNC(SIX_STATE, hid_motion_state) {
    int side = side_from_ref(c->x[1]);
    if (side < 0 && c->x[1] && LD32(c->x[1])) {
        if (getenv("ROSE_TRACE_MOTION")) LOG("[motion] SDK fallback handle %#x (lr %llx)\n", LD32(c->x[1]), c->x[30]);
        guest_call(c, guest_sym(SIX_STATE));
        return;
    }
    SixAxisSample *out = (SixAxisSample *)(uintptr_t)c->x[0];
    if (out && side >= 0 && copy_motion_states(side, out, 1)) {
        trace_guest_motion(c, side, out);
    } else if (out) {
        *out = (SixAxisSample){.direction = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    }
}

HLE_FUNC(SIX_AT_REST, hid_motion_at_rest) {
    int side = side_from_ref(c->x[0]);
    if (side < 0) { guest_call(c, guest_sym(SIX_AT_REST)); return; }
    SixAxisSample sample;
    bool resting = true;
    if (copy_motion_states(side, &sample, 1)) {
        const float *w = sample.angular_velocity;
        const float *a = sample.acceleration;
        float g2 = a[0]*a[0] + a[1]*a[1] + a[2]*a[2];
        resting = w[0]*w[0] + w[1]*w[1] + w[2]*w[2] < 0.0004f && fabsf(g2 - 1) < 0.2f;
    }
    c->x[0] = resting;
}

HLE_FUNC(SIX_SET_DRIFT, hid_motion_set_drift) {
    int side = side_from_ref(c->x[0]);
    if (side < 0) { guest_call(c, guest_sym(SIX_SET_DRIFT)); return; }
    pthread_mutex_lock(&motion_lock);
    if (c->x[1]) hands[side].drift_mode = LD32(c->x[1]);
    pthread_mutex_unlock(&motion_lock);
    c->x[0] = 0;
}

HLE_FUNC(SIX_GET_DRIFT, hid_motion_get_drift) {
    int side = side_from_ref(c->x[0]);
    if (side < 0) { guest_call(c, guest_sym(SIX_GET_DRIFT)); return; }
    pthread_mutex_lock(&motion_lock);
    c->x[0] = hands[side].drift_mode;
    pthread_mutex_unlock(&motion_lock);
}

HLE_FUNC(SIX_SET_FUSION, hid_motion_set_fusion) {
    int side = side_from_ref(c->x[0]);
    if (side < 0) { guest_call(c, guest_sym(SIX_SET_FUSION)); return; }
    pthread_mutex_lock(&motion_lock);
    hands[side].fusion = c->x[1] & 1;
    pthread_mutex_unlock(&motion_lock);
    c->x[0] = 0;
}

HLE_FUNC(SIX_GET_FUSION, hid_motion_get_fusion) {
    int side = side_from_ref(c->x[0]);
    if (side < 0) { guest_call(c, guest_sym(SIX_GET_FUSION)); return; }
    pthread_mutex_lock(&motion_lock);
    c->x[0] = hands[side].fusion;
    pthread_mutex_unlock(&motion_lock);
}

HLE_FUNC(SIX_SET_PARAMETERS, hid_motion_set_parameters) {
    int side = side_from_ref(c->x[0]);
    if (side < 0) { guest_call(c, guest_sym(SIX_SET_PARAMETERS)); return; }
    float values[2];
    for (unsigned i = 0; i < 2; i++) memcpy(&values[i], &c->v[i], sizeof values[i]);
    pthread_mutex_lock(&motion_lock);
    if (isfinite(values[0]) && values[0] >= 0 && values[0] <= 1 &&
        isfinite(values[1]) && values[1] >= 0 && values[1] <= 1) {
        hands[side].fusion_power = values[0];
        hands[side].fusion_range = values[1];
    }
    pthread_mutex_unlock(&motion_lock);
    c->x[0] = 0;
}

HLE_FUNC(SIX_GET_PARAMETERS, hid_motion_get_parameters) {
    int side = side_from_ref(c->x[2]);
    if (side < 0) { guest_call(c, guest_sym(SIX_GET_PARAMETERS)); return; }
    pthread_mutex_lock(&motion_lock);
    if (c->x[0]) memcpy((void *)(uintptr_t)c->x[0], &hands[side].fusion_power, sizeof(float));
    if (c->x[1]) memcpy((void *)(uintptr_t)c->x[1], &hands[side].fusion_range, sizeof(float));
    pthread_mutex_unlock(&motion_lock);
    c->x[0] = 0;
}

HLE_FUNC(SIX_RESET_PARAMETERS, hid_motion_reset_parameters) {
    int side = side_from_ref(c->x[0]);
    if (side < 0) { guest_call(c, guest_sym(SIX_RESET_PARAMETERS)); return; }
    pthread_mutex_lock(&motion_lock);
    reset_fusion_parameters(&hands[side]);
    pthread_mutex_unlock(&motion_lock);
}

HLE_FUNC(SIX_FIRMWARE, hid_motion_firmware) {
    if (side_from_ref(c->x[0]) < 0) { guest_call(c, guest_sym(SIX_FIRMWARE)); return; }
    c->x[0] = 0;
}
