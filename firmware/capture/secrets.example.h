// secrets.example.h  -  template. Copy to secrets.h (gitignored) and fill in.
// Wi-Fi networks Cappy will try; the strongest known one in range wins. Add or remove lines.
static const Net NETWORKS[] = {
  { "your-home-ssid",    "your-home-password" },
  { "your-phone-hotspot", "your-hotspot-password" },   // 2.4 GHz only
};

// Your deployed capture-endpoint Worker, and the TOKEN secret you set on it.
static const char* TOKEN    = "change-me";
static const char* ENDPOINT = "https://capture-endpoint.<your-subdomain>.workers.dev";
