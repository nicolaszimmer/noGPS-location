# SPDX-License-Identifier: AGPL-3.0-or-later
"""Names for the network codes (country-network) cells send. Only where they are sure; else the code itself is shown."""

NAMES = {
    "262-01": "Telekom", "262-02": "Vodafone", "262-03": "O2", "262-07": "O2", "262-23": "1&1",     # Germany
    "232-01": "A1", "232-03": "Magenta", "232-05": "Drei", "232-07": "Magenta", "232-10": "Drei",   # Austria
    "228-01": "Swisscom", "228-02": "Sunrise", "228-03": "Salt",                                    # Switzerland
    "234-10": "O2", "234-15": "Vodafone", "234-20": "Three", "234-30": "EE", "234-33": "EE",        # United Kingdom
    "310-260": "T-Mobile", "310-410": "AT&T", "311-480": "Verizon", "313-100": "FirstNet",          # United States
}


def name(plmns: list[str]) -> str:
    return ", ".join(dict.fromkeys(NAMES.get(p, p) for p in plmns))
