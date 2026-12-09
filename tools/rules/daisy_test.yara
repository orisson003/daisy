rule DAISY_TEST_EICAR : test {
    meta:
        description = "The standard antivirus test file (EICAR): harmless, made to check that malware scanners work."
        malware = "EICAR test file"
        tc_detection_type = "Test file"
        category = "TEST"
    strings:
        $e = "X5O!P%@AP[4\\PZX54(P^)7CC)7}$EICAR-STANDARD-ANTIVIRUS-TEST-FILE!$H+H*"
    condition:
        $e
}
