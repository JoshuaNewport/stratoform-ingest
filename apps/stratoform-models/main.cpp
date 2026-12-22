// stratoform-models - NWP model runs (HRRR, GFS, RRFS, GEFS) -> .RDA grid frames. The
// implementation lives in models/ (sci::models).
#include "sci/models/ModelsProcessor.h"

int main(int argc, char** argv) {
    return sci::models::run(argc, argv);
}
