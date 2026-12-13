#pragma once

#include "TPS53647.h"

class TPS53667 : public TPS53647 {
protected:
    uint8_t m_disableMask = 0;   // Galaxy Mind: phases disabled via MFR_SPECIFIC_24
    uint8_t m_savedMfr21 = 0xff;
    int m_numPhasesCfg = 0;
    virtual void set_phases(int num_phases);
    void applyDegradedSettings();
    void restoreStockSettings();
    bool testMask(uint8_t mask, int round);

public:
    TPS53667();

    virtual bool init(int num_phases, int imax, float ifault);

    virtual void status();

    virtual bool supportsPhaseIsolation() { return m_numPhasesCfg == 6; }
    virtual uint8_t detectBadPhase();
};
