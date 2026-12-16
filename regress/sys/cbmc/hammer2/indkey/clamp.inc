	if (parent->bref.type == HAMMER2_BREF_TYPE_INDIRECT &&
	    keybits >= parent->bref.keybits) {
		keybits = parent->bref.keybits;
		key = parent->bref.key;
	}
