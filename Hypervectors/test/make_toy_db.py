#!/usr/bin/env python3
"""Generate the made-up toy hypervector database used in the README demo.

Nothing here comes from real SRA data. We invent random sets of 64-bit "hashes"
(standing in for FracMinHash values), plant some overlap between them, and project
them with exactly the same random projection as src/random_projection.cpp.
The result has the same on-disk format as the real database:

    test/toy_db/dimension.txt     dimension of the vectors
    test/toy_db/vectors.bin       int16 vectors, concatenated, row i = i-th line of vector_norms.txt
    test/toy_db/vector_norms.txt  "<accession> <norm>", every line padded to 19 chars + "\n"
    test/toy_db/metadata.tsv      made-up metadata, same columns as the real metadata
    test/toy_query.bin            two made-up query vectors (what `dna_to_vector` would output)

Usage:  python3 test/make_toy_db.py        (needs numpy; run from the Hypervectors folder)
The output is deterministic (fixed seed).
"""
import os
import numpy as np

D = 2048
SEED = 20231201
HERE = os.path.dirname(os.path.abspath(__file__))
DB = os.path.join(HERE, "toy_db")

M64 = np.uint64(0xFFFFFFFFFFFFFFFF)


def project(hashes, d=D):
    """Same maths as transform_set_into_vector() in src/random_projection.cpp."""
    h = np.asarray(sorted(hashes), dtype=np.uint64)
    vec = np.zeros(d, dtype=np.int64)
    with np.errstate(over="ignore"):
        for i in range(0, d, 64):
            x = h + np.uint64(i)
            x = x + np.uint64(0x9E3779B97F4A7C15)
            x = (x ^ (x >> np.uint64(30))) * np.uint64(0xBF58476D1CE4E5B9)
            x = (x ^ (x >> np.uint64(27))) * np.uint64(0x94D049BB133111EB)
            x = x ^ (x >> np.uint64(31))
            n = min(64, d - i)
            bits = (x[:, None] >> np.arange(n, dtype=np.uint64)[None, :]) & np.uint64(1)
            vec[i:i + n] = (1 - 2 * bits.astype(np.int64)).sum(axis=0)
    assert np.abs(vec).max() < 2 ** 15, "set too large for int16"
    return vec.astype("<i2")


rng = np.random.default_rng(SEED)


def fresh(n):
    return set(int(v) for v in rng.integers(0, 2 ** 64 - 1, size=n, dtype=np.uint64))


def variant(base, keep_fraction, total_size):
    """A set sharing `keep_fraction` of `base`, padded with fresh hashes to `total_size`."""
    base = sorted(base)
    k = int(len(base) * keep_fraction)
    kept = set(int(v) for v in rng.choice(np.array(base, dtype=np.uint64), size=k, replace=False))
    return kept | fresh(max(0, total_size - len(kept)))


# --- three groups of related "datasets" and some unrelated ones -------------------------
base_a, base_b, base_c = fresh(4000), fresh(4000), fresh(4000)
# group B partly overlaps group A (so A-queries see them at a lower similarity)
base_b = set(list(base_b)[:2500]) | set(list(base_a)[:1500])

entries = []  # (biome, hash set)
for keep, size in [(1.0, 4000), (0.9, 4200), (0.8, 3800), (0.7, 4500), (0.55, 4000),
                   (0.45, 5000), (0.3, 3500), (0.2, 4000)]:
    entries.append(("human gut", variant(base_a, keep, size)))
for keep, size in [(0.9, 4000), (0.7, 3600), (0.6, 4400), (0.5, 4000), (0.4, 3000), (0.3, 4200)]:
    entries.append(("marine", variant(base_b, keep, size)))
for keep, size in [(0.95, 3000), (0.8, 3500), (0.65, 4000), (0.5, 3200), (0.35, 3800), (0.25, 4100)]:
    entries.append(("soil", variant(base_c, keep, size)))
for size in [2500, 3000, 3500, 4000, 4500, 5000, 3200, 3800, 4200, 2800]:
    entries.append(("freshwater", fresh(size)))

order = rng.permutation(len(entries))          # so the database is not sorted by group
entries = [entries[i] for i in order]
names = [f"TOY{i + 1:06d}" for i in range(len(entries))]

# --- write the database ------------------------------------------------------------------
os.makedirs(DB, exist_ok=True)
vectors = [project(s) for _, s in entries]
with open(os.path.join(DB, "vectors.bin"), "wb") as f:
    for v in vectors:
        f.write(v.tobytes())
with open(os.path.join(DB, "dimension.txt"), "w") as f:
    f.write(f"{D}\n")
with open(os.path.join(DB, "vector_norms.txt"), "w", newline="\n") as f:
    for name, v in zip(names, vectors):
        norm = float(np.sqrt((v.astype(np.int64) ** 2).sum() / D))   # = norm after dividing by sqrt(d)
        f.write(f"{name} {norm:.6g}".ljust(19) + "\n")                # query.cpp seeks to index * 20

# --- metadata (made up; same 42 columns as the real metadata table) --------------------------
cols = ("acc assay_type center_name consent experiment sample_name instrument librarylayout "
        "libraryselection librarysource platform sample_acc biosample organism sra_study "
        "releasedate bioproject mbytes loaddate avgspotlen mbases insertsize library_name "
        "biosamplemodel_sam collection_date_sam geo_loc_name_country_calc "
        "geo_loc_name_country_continent_calc geo_loc_name_sam ena_first_public_run "
        "ena_last_update_run sample_name_sam datastore_filetype datastore_provider "
        "datastore_region attributes jattr run_file_version lat_lon elevation country biome "
        "confidence").split("\n")[0].split()
assert len(cols) == 42
organism = {"human gut": "human gut metagenome", "marine": "marine metagenome",
            "soil": "soil metagenome", "freshwater": "freshwater metagenome"}
with open(os.path.join(DB, "metadata.tsv"), "w", newline="\n") as f:
    f.write("\t".join(cols) + "\n")
    for i, (name, (biome, s)) in enumerate(zip(names, entries)):
        row = dict.fromkeys(cols, "")
        row.update(acc=name, assay_type="WGS", center_name="TOY_CENTER", consent="public",
                   experiment=f"TOYX{i + 1:06d}", sample_name=f"TOY_SAMPLE_{i + 1}",
                   instrument="Illumina NovaSeq 6000", librarylayout="PAIRED",
                   libraryselection="RANDOM", librarysource="METAGENOMIC", platform="ILLUMINA",
                   sample_acc=f"TOYS{i + 1:06d}", biosample=f"TOYB{i + 1:06d}",
                   organism=organism[biome], sra_study="TOYP000001", releasedate="2020-01-01",
                   bioproject="TOYPRJ000001", mbytes=str(100 + i), mbases=str(500 + i),
                   biome=biome)
        f.write("\t".join(row[c] for c in cols) + "\n")

# --- two query vectors ----------------------------------------------------------------------
queries = [variant(base_a, 0.6, 4000), variant(base_c, 0.7, 3500)]
with open(os.path.join(HERE, "toy_query.bin"), "wb") as f:
    for s in queries:
        f.write(project(s).tobytes())

print(f"wrote {len(names)} vectors of dimension {D} to {DB} and 2 query vectors to toy_query.bin")
