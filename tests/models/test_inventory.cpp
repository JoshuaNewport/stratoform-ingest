/**
 * test_inventory.cpp - reading the .idx and .index inventories (Inventory.h).
 * The lines are from real NBM, GFS and ECMWF files.
 */

#include "sci/models/Inventory.h"

#include <cassert>
#include <iostream>

using namespace sci::models;

int main() {
    {
        const auto l = parseIdx(
            "1:0:d=2026122912:TMAX:2 m above ground:0-12 hour max fcst:\n"
            "2:1500:d=2026122912:TMAX:2 m above ground:0-12 hour max fcst:ens std dev\r\n"
            "3:2500:d=2026122912:APCP:surface:6-12 hour acc fcst:prob >0.254:prob fcst 255/255\n"
            "not an inventory line\n"
            "4:4000:d=2026122912:APCP:surface:6-12 hour acc fcst:prob >2.54:prob fcst 255/255\n");
        assert(l.size() == 4);
        assert(l[0].start == 0 && l[0].end == 1499);
        assert(l[3].start == 4000 && l[3].end == -1);
        assert(l[0].var == "TMAX" && l[0].level == "2 m above ground" && l[0].when == "0-12 hour max fcst");
        assert(l[0].qual.empty() && l[1].qual == "ens std dev");

        // The plain forecast, its spread, and a probability are told apart.
        assert(matchesQualifier(l[0].qual, "") && !matchesQualifier(l[1].qual, ""));
        assert(matchesQualifier(l[1].qual, "ens std dev") && !matchesQualifier(l[0].qual, "ens std dev"));
        assert(matchesQualifier(l[2].qual, "prob >0.254"));
        assert(!matchesQualifier(l[3].qual, "prob >0.254"));
        assert(!matchesQualifier("prob >0.2545:x", "prob >0.254"));
        assert(matchesQualifier(l[2].qual, nullptr));
    }
    {
        // Submessages share an offset: both end before the next message.
        const auto l = parseIdx(
            "5.1:100:d=2026122912:UGRD:10 m above ground:1 hour fcst:\n"
            "5.2:100:d=2026122912:VGRD:10 m above ground:1 hour fcst:\n"
            "6:900:d=2026122912:TMP:2 m above ground:1 hour fcst:\n");
        assert(l[0].end == 899 && l[1].end == 899);
        assert(l[0].field == 1 && l[1].field == 2 && l[2].field == 0);
    }
    {
        const auto l = parseEcmwfIndex(
            "{\"domain\": \"g\", \"type\": \"fc\", \"step\": \"24\", \"levtype\": \"pl\", \"levelist\": \"500\", "
            "\"param\": \"gh\", \"_offset\": 1000, \"_length\": 500}\n"
            "{\"domain\": \"g\", \"type\": \"fc\", \"step\": \"24\", \"levtype\": \"sfc\", \"param\": \"tp\", "
            "\"_offset\": 0, \"_length\": 1000}\n"
            "{\"step\": \"24\", \"levtype\": \"sol\", \"param\": \"sot\", \"_offset\": 1500, \"_length\": 10}\n"
            "{\"step\": \"24\", \"levtype\": \"sfc\", \"param\": \"2t\"}\n");
        assert(l.size() == 2);   // soil levels and lines without a range are skipped
        assert(l[0].var == "gh" && l[0].level == "500 mb" && l[0].when == "24 hour fcst");
        assert(l[0].start == 1000 && l[0].end == 1499);
        assert(l[1].var == "tp" && l[1].level == "sfc" && l[1].when == "0-24 hour acc fcst");
    }
    assert(parseIdx("").empty() && parseEcmwfIndex("").empty());
    std::cout << "inventory: all tests passed\n";
    return 0;
}
