# WPA3-SAE interoperability references

- Ath12kWifi at 61c3fac122ccfdc54c4adc70eae93c545918928c. The SAE host tests and the supplicant source lock provided the interoperability reference for group 19 H2E.
- wpa_supplicant 2.12, the release pinned by Ath12kWifi at that commit. Its SAE implementation generated the independent H2E password-element fixture. Its EAPOL-Key implementation specifies the AKM 8 AES-CMAC behavior.
- RFC 4493 section 4 and RFC 5903 section 8.1 supply the public cryptographic test inputs and results.
