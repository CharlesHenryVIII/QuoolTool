#pragma once
#include "CashUtil/CashUtil.h"

struct CrimsonData {
    Path file;
};

void CrimsonInit(CrimsonData** data);
void CrimsonDestroy(CrimsonData** data);
void CrimsonImGui(CrimsonData& data);
