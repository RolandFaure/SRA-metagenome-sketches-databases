# SRA metagenomes hypervectors

This repository provides the database containing the hypervector sketches of all metagenomic accession of the SRA before December 2023, and the code needed to interact with it. You can directly interact with the database through the [similarity.logan-search.org](https://similarity.logan-search.org) website or you can download it locally (~50 GB uncompressed). The fundamental property of hypervectors is that the dot product between the hypervectors of datasets A and B is on average the size of their intersection.

This repository contains scripts and tutorials for interacting with the database. Specifically, it includes:
- [Instructions to download the hypervector database locally](#database-download)
- [Scripts to sketch your own datasets](#creating-hypervectors-from-custom-datasets)
- [Tools to compare locally sketched datasets against all SRA datasets](#comparing-datasets-against-the-database)
- [A small demo with a toy database that runs in under a second](#demo-toy-database)


## Database Download

The database can be downloaded using:
```
wget https://g-77cfc.ffdaa9.e229.data.globus.org/hypervector_db.tar.gz  
tar -xf hypervector_db.tar.gz                                            
```
This creates the folder `hypervector_db/`. This is the folder to give to `--db` below.

### Database Contents

In the database, you will find four files:

- **dimension.txt** — Contains a single number representing the dimension of the hypervectors (should be 2048)
- **vector_norms.txt** — A text file containing the accession name and norm of all the hypervectors, one line per vector. Every line is padded with spaces to exactly 19 characters plus the newline (20 bytes in total)
- **vectors.bin** — Contains all the hypervectors in byte format. Each vector is a concatenation of 2048 int32 values. Each value is stored as an int for convenience but should be divided by sqrt(2048) when used. The file is the concatenation of the hypervectors in the order described in `vector_norms.txt`
- **metadata.tsv** — Tab-separated metadata of the accessions (one header line, then one line per accession). It is not read by `query`; it is there to help you interpret the hits.

## Creating hypervectors from custom datasets

### Installation

Install the required [system requirements](#system-requirements), for example with conda (the first install takes a few minutes, depending on your connection):

```bash
conda install main::pkg-config conda-forge::sourmash-minimal conda-forge::eigen
```

Clone the repository and build the project (`make` takes about 10 seconds on a 2-core machine):

```bash
git clone https://github.com/RolandFaure/SRA-metagenome-sketches-databases.git
cd SRA-metagenome-sketches-databases/Hypervectors
make
```

Executables will be created in the `SRA-metagenome-sketches-databases/Hypervectors/bin/` directory. Check the installation by running (from the `Hypervectors` folder):

```bash
./bin/dna_to_vector --help
```

### Creating Hypervectors of Your Datasets
The input file can be a fasta or fastq file, optionally gzipped. The output is a binary file containing the hypervector of your dataset.

```bash
./bin/dna_to_vector <input.fa/fq[.gz]> <output.bin>
```

While it runs, `dna_to_vector` writes a temporary sketch next to your input file (`<input>.sig`) and deletes it at the end, so the folder containing the input must be writable.

#### Options

- `-m, --mode <M>` — Processing mode: `reads` or `assembly` (default: `assembly`)
  - `assembly`: Use all k-mers from the dataset
  - `reads`: Keep only k-mers with abundance ≥ 2 (filters out single-occurrence k-mers)
- `-d, --dim <N>` — Target dimension for random projection (default: 2048)
- `-k <N>` — K-mer size for sourmash (default: 31)
- `-s <N>` — Scaled factor for sourmash (default: 1000)
- `-h, --help` — Show help message

**Note:** Do not change `-d`, `-k`, or `-s` if you want to interact with the downloadable database.

#### Modes Explained

- **assembly**: Uses all k-mers detected in the input file.
- **reads**: Filters k-mers by abundance, keeping only those seen 2 or more times. This is useful for sequencing reads, which often contain errors that manifest as unique k-mers (seen only once). Filtering out these singletons reduces noise.

#### Output Format

The `.bin` file contains a byte-packed vector where each value is stored as an int16 (2048 values, so 4,096 bytes for one vector). Values should be divided by sqrt(d) before local usage or uploaded as such on similarity.logan-search.org and in other commands of this tool suite.

### Comparing Datasets Against the Database

To find SRA accessions with the highest Jaccard similarity to your dataset(s):

1. Sketch your dataset(s) using the script [above](#creating-hypervectors-of-your-datasets)
2. If you have multiple hypervectors, concatenate them into a single bin file
3. Upload the sketch to [similarity.logan-search.org](https://similarity.logan-search.org) or run the `query` script against the local database:

```bash
./bin/query --query <file> --db <folder> --output <file> \
            [--num_threads <int>] [--top_k <int>] [--help]
```

`<folder>` is the database folder (`hypervector_db` for the full database). `--top_k` defaults to 10, and only hits with an estimated Jaccard similarity of at least 0.05 are reported.

This returns a TSV file with the top `k` most similar accessions in the SRA (up to 2023) ranked by Jaccard similarity. The three columns are:
- Index of your query (if multiple hypervectors were queried)
- Accession hit
- Jaccard similarity

## Tutorial

Let's find the most similar SRA datasets to DRR018843. In practice, this will work with any dataset. This needs the full database (see [Database Download](#database-download)) and `sourmash` on your `PATH`.
First, download the DRR018843 reads with the sra-tools `fastq-dump` command:

```bash
conda install bioconda::sra-tools #if not already installed
fastq-dump DRR018843
#or go on https://trace.ncbi.nlm.nih.gov/Traces/?view=run_browser&acc=DRR018843 and manually download
```

Then, from the `Hypervectors` folder, sketch the dataset to create a hypervector. Use the `reads` mode since this is a sequencing dataset, in order to filter out single-occurrence k-mers, which likely represent sequencing errors:

```bash
./bin/dna_to_vector DRR018843.fastq DRR018843.bin -m reads
```

Finally, query the hypervector against the database to obtain the top 100 most similar SRA datasets:

```bash
./bin/query --query DRR018843.bin --db path/to/hypervector_db --output DRR018843_results.tsv --top_k 100
```

You should obtain a TSV file which looks like this:

```
QueryIndex      Accession       Jaccard_Similarity
0       DRR018843       1
0       DRR018849       0.238232
0       DRR018904       0.199214
0       DRR018911       0.189668
0       DRR018892       0.182519

```

## Demo: toy database

The folder `test/` contains a small made-up database so that you can check the installation, without downloading anything and without sourmash. **Nothing in it comes from real data.** It contains 30 invented accessions (`TOY000001` to `TOY000030`) whose hypervectors were generated from random sets of hashes, with planted overlaps between some of them. It also contains two made-up query vectors in `test/toy_query.bin`:

| Path | Content |
|---|---|
| `test/toy_db/` | the toy database, in the same format as the real one (four files, see [Database Contents](#database-contents); the vectors are stored as int16, which is what `query` reads) |
| `test/toy_query.bin` | two query hypervectors (query 0 and query 1) |
| `test/toy_query_expected.tsv` | the output you should obtain |
| `test/make_toy_db.py` | the script that generated all of the above (`python3 test/make_toy_db.py`, needs numpy) |

Once you have run `make`, from the `Hypervectors` folder:

```bash
./bin/query --query test/toy_query.bin --db test/toy_db --output toy_results.tsv --top_k 5
diff toy_results.tsv test/toy_query_expected.tsv && echo "demo OK"
```

The tool prints a few progress lines (it should report 2 query vectors and 30 database vectors, dimension 2048) and finishes in well under a second (about 5 ms on a 2-core machine). `toy_results.tsv` should be identical to `test/toy_query_expected.tsv`:

```
QueryIndex	Accession	Jaccard_Similarity
0	TOY000010	0.418058
0	TOY000015	0.331305
0	TOY000004	0.315258
0	TOY000011	0.24009
0	TOY000027	0.191102

1	TOY000012	0.579212
1	TOY000006	0.460691
1	TOY000014	0.323421
1	TOY000028	0.282133
1	TOY000013	0.19679

```

## System requirements

**Operating system.** Tested on Linux on x86-64, Ubuntu 24.04.

**Software dependencies.**

| Software | Needed for | Tested version |
|---|---|---|
| g++ with C++17 and OpenMP support | building (`make`) | 13.3.0 |
| GNU make, pkg-config | building | GNU Make 4.3 |
| [Eigen](https://eigen.tuxfamily.org) 3 (header-only) | building `query` | 3.3.90 (development snapshot) |
| [sourmash](https://sourmash.readthedocs.io) command-line tool, **on your `PATH`** | `dna_to_vector` only | 4.9.4 |
| Python 3 with numpy | regenerating the toy data (optional) | numpy 2.5.3 |
| [sra-tools](https://github.com/ncbi/sra-tools) | the SRA tutorial only |  |

`dna_to_vector` runs `sourmash sketch ...` through the shell, so `sourmash` must be callable from the directory where you run it. If you installed it in a conda environment, activate that environment first; otherwise the tool stops with "Failed to generate sourmash sketch".


## License

MIT License - See [LICENSE](LICENSE) for details
