from pathlib import Path
Path("typed.ini").write_text('[server]\nhost = "localhost"\nport = 8080\ntimeout = 3.5\nenabled = true\n')
for n in (10, 1000, 100000):
    with open(f"{n}.ini", "w") as f:
        for i in range(n):
            if i % 1000 == 0:
                print(f"[group{i//1000}]", file=f)
            value = (str(i), "3.5", '"localhost"', "true")[i%4]
            print(f"key{i} = {value}", file=f)
