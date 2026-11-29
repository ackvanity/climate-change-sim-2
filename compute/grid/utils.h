#ifndef GRID_UTIL_H
#define GRID_UTIL_H
#include "mp-units/math.h"
#include "mp-units/systems/isq.h"
#include "mp-units/systems/si.h"
using namespace mp_units;
namespace unit = mp_units::si::unit_symbols;

using AngularFrequency = quantity<isq::angular_frequency[unit::rad / unit::s]>;
using Phase = quantity<isq::phase_angle[unit::rad]>;
using Conductance = quantity<isq::conductance[unit::S]>;
using Power = quantity<isq::power[unit::W]>;
using Energy = quantity<isq::energy[unit::J]>;
using Torque = quantity<isq::torque[unit::J]>;
using Resistance = quantity<isq::resistance[unit::ohm]>;
using Voltage = quantity<isq::voltage[unit::V]>;
using Current = quantity<isq::electric_current[unit::A]>;
using Time = quantity<isq::time[unit::s]>;
using Length = quantity<isq::length[unit::m]>;
using Capacitance = quantity<isq::capacitance[unit::F]>;
using Inductance = quantity<isq::inductance[unit::H]>;
using InductancePerLength =
    quantity<isq::inductance[unit::H] / isq::length[unit::m]>;
using CapacitancePerLength =
    quantity<isq::capacitance[unit::F] / isq::length[unit::m]>;
using Frequency = quantity<isq::frequency[unit::Hz]>;

// std::sqrt is not constexpr until C++26, so define our own constants

constexpr double C_SQRT_2 = 1.4142135623730951;
constexpr double C_SQRT_3 = 1.7320508075688772;
constexpr double C_SQRT_6 = 2.449489742783178;
#endif