# Smoke input first, then site inputs in quick-first order. The greeting uses one input.
CASES = {
    "nsieve": {
        6: "52074\n27608\n14683",
        10: "679461\n356244\n187134",
        12: "2488465\n1299069\n679461",
    },
    "spectral-norm": {
        100: "1274219991",
        2000: "1274224152",
        4000: "1274224153",
        8000: "1274224153",
    },
    "fannkuch-redux": {
        7: "228 16",
        10: "73196 38",
        11: "556355 51",
    },
    "helloworld": {"QwQ": "Hello world QwQ!"},
    "coro-prime-sieve": {
        30: "sha256:ad6bc968bdabdec3f3659a3f8c6c047477016b3032965df549ebffe2cb10c6c5",
        1000: "sha256:18ac898998c81cb9eb52d37be6cd452a3b19babedbdd5cc6e8ffff20e7c2b048",
        4000: "sha256:d92f3c0e91e5c70e7e76bc984b2dd59d00e9c178b7cfa6f9e17624900e200e73",
    },
    "mandelbrot": {
        64: "4860087846938597880",
        1000: "5433986506640018092",
        5000: "8310310449100445431",
    },
    "nbody": {
        1000: "-169075164\n-169087605",
        500000: "-169075164\n-169096567",
        5000000: "-169075164\n-169083134",
    },
    "binarytrees": {
        8: "1023\n7936\n8128\n8176\n511",
        15: "131071\n1015808\n1040384\n1046528\n1048064\n1048448\n1048544\n65535",
        18: "1048575\n8126464\n8323072\n8372224\n8384512\n8387584\n8388352\n8388544\n8388592\n524287",
    },
    "merkletrees": {
        8: "512\n4096\n4096\n4096\n256",
        15: "65536\n524288\n524288\n524288\n524288\n524288\n524288\n32768",
        17: "262144\n2097152\n2097152\n2097152\n2097152\n2097152\n2097152\n2097152\n131072",
    },
    "lru": {
        "10 1000": "74\n926",
        "100 500000": "48413\n451587",
        "1000 1000000": "100135\n899865",
        "1000 3000000": "301110\n2698890",
    },
    "edigits": {
        100: "sha256:72a11d8b2d172be395450f25fca02948ccc0c56c750f2f73ef859f6fa071c28f",
        100000: "sha256:803015139082c2d3d17311b6c8e3aa540bb68610565546d279c154c4b43f5654",
        250001: "sha256:1af52b08e462e8fe0d36587561a25e9f08512bfb74a79c75456d45f4a7a08ada",
    },
    "pidigits": {
        100: "sha256:40e7f7c4009ccc0b82cc91c4349b5e047703cf42b00f9dec3f34d798f19045bd",
        4000: "sha256:31d4e1553b3ce0b6970d717b95e9adb6ad508b50fad2fbfbf6d483a7f091b545",
        8000: "sha256:f8abf8b29cf840eb476627f2aea82720c11cc5880f0b69f2a2e2e61a7e06e4d4",
    },
    "fasta": {
        1000: "sha256:62d1e8d0df7938d2aefda9a37887e0389231ea72c099c29a51afb6edca1bdc73",
        250000: "sha256:c79f4de8054a37bd3f114db149fdd548d25dbeeebe91bdf26049b08b68dbcafe",
        2500000: "sha256:e3600e481ef68b6cd9ac155f93f40ff06a4094128f62895eb37b28ebad7cab72",
    },
    "knucleotide": {
        1000: "sha256:7f21cfc56b39fa435a5987b8f67a2417dc4998c2d4dc18ce32dcea550314e846",
        250000: "sha256:dbc6e74507967c93745c25b8c954f8e9f5d6a098d789e76c82a8145876e65653",
        2500000: "sha256:6c75ef2c4c250c7f85865d21acf9e76e274202269f45c8cbb5a0103f0ddb9d9c",
    },
    "regex-redux": {
        1000: "sha256:9f417691b946e86f2a86df4340c17f8b5c7bd5f977df525072c66c89b8a656f1",
        250000: "sha256:98862e32387b72f88bb5d38254e07d331b3c4f6a8c2b117acc7fab637a51574d",
        2500000: "sha256:748eca93d5c697e917d9209160ae63967afca436ea41678f48b308e2b187179f",
    },
    "json-serde": {
        "sample 2": "5019877480387901144 11500548512933108859",
        "sample 5000": "5019877480387901144 16403186359550807285",
        "canada 15": "16242393110670391685 12856019713667035517",
    },
    "http-server": {10: "55", 500: "125250", 3000: "4501500"},
    "secp256k1": {
        1: "bac4db182bd8e59da66ec3b0e1759a102ff7308a916cccb51c68253d4bf32c16"
           "a6bf6c1c8c9261f65983cfb987e0e8b4b8a7cc34376454b27f5adf7e36dc15d0",
        500: "93e0dbc8ce66957d9cb530401d600872da9a2006ed1434149658574b96c43f0c"
             "ed16c865d905e160bdf3975ab84d6d766e56101581cad25412e4d5f816fddc72",
        2000: "d41849783259ae4600c481788037d409daf24947c75b43777158fb0ca44b2114"
              "592999c4571d73e5d98a89bc3abcf02e2111724dcbd5aa770e703141823efb0c",
    },
}


def inputs(case, preset):
    values = list(CASES[case].items())
    if preset == "smoke" or len(values) == 1:
        return values[:1]
    return values[1:2] if preset == "quick" else values[1:]
