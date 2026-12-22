SECTIONS {
 .probe_text : { __test_code_start = .; KEEP(*(.c23.text)); __test_code_end = .; }
} INSERT AFTER .text;
SECTIONS {
 .probe_data : { __test_data_start = .; KEEP(*(.c23.data)); __test_data_end = .; }
} INSERT AFTER .data;
