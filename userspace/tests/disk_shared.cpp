// Module TLS and constructor data must come from the disk-only DSO.
__thread int disk_tls = 31;
int disk_bias;

__attribute__((constructor)) static void setup() {
    disk_bias = 11;
    ++disk_tls;
}

extern "C" int disk_answer() {
    return disk_tls + disk_bias;
}
