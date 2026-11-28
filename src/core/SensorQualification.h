#pragma once

namespace lhm::telemetry {
enum class Qualification { Candidate, Confirmed };
enum class SensorQualification { Standard, ExperimentalApproved, ResearchCandidate, Blocked };

struct SensorEligibility {
    SensorQualification qualification = SensorQualification::Standard;
    bool profileMatches = false;
    Qualification transportQualification = Qualification::Candidate;
    bool enabledByDefault = false;

    [[nodiscard]] constexpr bool permitsPolling(bool experimentalEnabled) const
    {
        return qualification == SensorQualification::Standard
            || ((experimentalEnabled || enabledByDefault) && qualification == SensorQualification::ExperimentalApproved
                && profileMatches && transportQualification == Qualification::Confirmed);
    }

    friend bool operator==(const SensorEligibility&, const SensorEligibility&) = default;
};
}
