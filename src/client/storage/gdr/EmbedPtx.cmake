file(READ "${PTX}" code)
file(WRITE "${OUTPUT}" "static const char kGdrPtx[] = R\"ptx(${code})ptx\";\n")
