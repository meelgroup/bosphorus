/*****************************************************************************
Copyright (C) 2016  Security Research Labs
Copyright (C) 2018  Davin Choo, Kian Ming A. Chai, DSO National Laboratories
Copyright (C) 2018  Mate Soos

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
***********************************************/

#include "bosphorus.hpp"

#include "GitSHA1.hpp"
#include "elimlin.hpp"
#include "extendedlinearization.hpp"
#include "dimacscache.hpp"
#include "gaussjordan.hpp"
#include "replacer.hpp"
#include "time_mem.h"
#include "bosphincludes.hpp"
#include "anfstats.hpp"
#include <algorithm>
#include <memory>
#include <unordered_set>
#ifdef BOSPH_OPENMP
#include <omp.h>
#endif
#include "elimlin.hpp"
#include "extendedlinearization.hpp"
#include "simplifybysat.hpp"
#include "anf.hpp"
#include "cnf.hpp"
#include "configdata.hpp"
#include "simplifybysat.hpp"

using Bosph::Clause;
using BLib::ConfigData;

class PrivateData {
public:
    ConfigData config;
    // The CNF built for SAT-based simplification uses the standard
    // (one variable per monomial) strategy: the facts SimplifyBySat extracts
    // from the solver are only understood for monomial variables, so the
    // partner strategies would hide most of them. They are used for the
    // output CNF only. This is config with doPartner turned off.
    ConfigData sat_config;
    PrivateData()
    {
        sat_config.doPartner = false;
        sat_config.xorClauses = true; // the solver is CryptoMiniSat: XORs are native
    }
    BoolePolyRing* pring = nullptr;
    vector<Clause> clauses_needed_for_anf_import;
    vector<BoolePolynomial> learnt;
    // stableHash of every fact ever learnt by XL/ElimLin/SAT: a fact that
    // was learnt before is not new even if the in-place rules have since
    // rewritten the equation it became into another form (otherwise XL
    // keeps re-learning the same linear equations and the loop never ends)
    std::unordered_set<BoolePolynomial::hash_type> ever_learnt;
    bool is_new_fact(const BoolePolynomial& p)
    {
        return ever_learnt.insert(p.stableHash()).second;
    }

    bool read_in_data = false;
};

void output_anf_to_cnf_map(const BLib::ANF* anf, const BLib::CNF* cnf,
                    std::ofstream& ofs)
{
    for (size_t i = 0; i < anf->getRing().nVariables(); i++) {
        Lit l = anf->getReplaced(i);
        BooleVariable v(l.var(), anf->getRing());
        if (l.sign()) {
            ofs << "c Internal ANF map " << i + 1 << " = 1+x(" << cnf->getVarForMonom(v) << ")"
                << endl;
        } else {
            ofs << "c Internal ANF map " << i + 1 << " = x(" << cnf->getVarForMonom(v) << ")"
                << endl;
        }
    }
    for (size_t i = 0; i < cnf->getNumVars(); ++i) {
        switch (cnf->getVarKind(i)) {
            case BLib::CNF::kind_var:
                break;
            case BLib::CNF::kind_monom: {
                const BooleMonomial mono = cnf->getMonomForVar(i);
                assert(i == cnf->getVarForMonom(mono));
                ofs << "c Internal ANF map " << i + 1 << " = " << mono << endl;
                break;
            }
            case BLib::CNF::kind_chunk:
                // partner strategy: one CNF variable for a sum of monomials
                ofs << "c Internal ANF map " << i + 1 << " = "
                    << cnf->getPolyForVar(i) << endl;
                break;
            case BLib::CNF::kind_cut:
                ofs << "c Internal XOR cut " << i + 1 << " = "
                    << cnf->getPolyForVar(i) << endl;
                break;
            case BLib::CNF::kind_lineral:
                ofs << "c Internal ANF map " << i + 1 << " = "
                    << cnf->getPolyForVar(i) << endl;
                break;
        }
    }
}

void output_cnf(
    std::string output_cnf_fname,
    PrivateData* dat,
    const BLib::ANF* anf,
    const BLib::CNF* cnf,
    const set<size_t>& proj)
{
    std::ofstream ofs;
    ofs.open(output_cnf_fname);
    if (!ofs) {
        std::cerr << "c Error opening file \"" << output_cnf_fname
                  << "\" for writing\n";
        exit(-1);
    }

    if (dat->config.writecomments) {
        ofs << "c Executed arguments: " << dat->config.executedArgs << endl;
    }
    ofs << *cnf;
    // The projection set of the input ('c p show ... END' in the ANF) is
    // written as the CNF's 'c p show' line, over the CNF variables of the
    // same ANF variables, so that a count over the projected variables of
    // the CNF is the count over the projected variables of the ANF: every
    // auxiliary variable is a function of the original ones.
    const bool show = dat->config.projShow == 1 ||
        (dat->config.projShow == 2 && anf->proj_set_given());
    if (show) cnf->write_projection_set(&ofs, proj);

    ofs << "c Learnt " << dat->learnt.size() << " fact(s), not all of which have been dumped\n";
    if (dat->config.writecomments) {
        for (const BoolePolynomial& poly : dat->learnt) {
            ofs << "c " << poly << endl;
        }
        ofs << "c Given mapping below." << endl;
        output_anf_to_cnf_map(anf, cnf, ofs);
    }
    ofs.close();
}

// M4RI and BRiAl parallelise with OpenMP, which defaults to every core. The
// setting is per calling thread, so it is renewed on each entry point.
static void limit_library_threads(unsigned int n)
{
#ifdef BOSPH_OPENMP
    omp_set_num_threads(std::max(1u, n));
#else
    (void)n;
#endif
}

Bosphorus::Bosphorus()
{
    dat = new PrivateData;
    limit_library_threads(dat->config.numThreads);
}

Bosphorus::~Bosphorus()
{
    delete dat->pring;
    delete dat;
}

void Bosphorus::check_library_in_use()
{
    if (dat->read_in_data) {
        cout << "ERROR: data already read in."
             << " You can only read in *one* ANF or CNF per library creation"
             << endl;
        exit(-1);
    }
    dat->read_in_data = true;

    assert(dat->clauses_needed_for_anf_import.empty());
    //     assert(anf == nullptr);
    //     assert(cnf = nullptr);
    assert(dat->pring == nullptr);
}

Bosph::ANF* Bosphorus::read_anf(const char* fname)
{
    assert(fname != NULL);
    check_library_in_use();

    // First pass: the variables (x<N> or named) and the ring size
    const BLib::ANF::Names names = BLib::ANF::scanFile(fname);
    dat->pring = new BoolePolyRing(names.ring_size);
    for (size_t i = 0; i < names.names.size(); i++) {
        if (!names.names[i].empty()) {
            dat->pring->setVariableName(i, names.names[i].c_str());
        }
    }
    auto anf = new BLib::ANF(dat->pring, dat->config);
    anf->readFile(fname, &names);
    return (Bosph::ANF*)anf;
}

Bosph::ANF* Bosphorus::start_cnf_input(uint32_t max_vars)
{
    dat->pring = new BoolePolyRing(max_vars);
    auto anf = new BLib::ANF(dat->pring, dat->config);
    return (Bosph::ANF*)anf;
}

void Bosphorus::add_clause(Bosph::ANF* anf, const std::vector<int>& clause)
{
    BoolePolynomial poly(1, *dat->pring);
    for (const int lit: clause) {
        assert(lit != 0);
        BoolePolynomial alsoAdd(*dat->pring);
        if (lit < 0)
            alsoAdd = poly;
        poly *= BooleVariable(std::abs(lit)-1, *dat->pring);
        poly += alsoAdd;
    }
    ((BLib::ANF*)anf)->addBoolePolynomial(poly);
}

Bosph::ANF* Bosphorus::read_cnf(const char* fname)
{
    check_library_in_use();

    Bosph::DIMACS* dimacs = parse_cnf(fname);
    return chunk_dimacs(dimacs);
}

Bosph::DIMACS* Bosphorus::parse_cnf(const char* fname)
{
    BLib::DIMACSCache* dimacs = new BLib::DIMACSCache(fname);
    return (Bosph::DIMACS*)dimacs;
}

Bosph::DIMACS* Bosphorus::new_dimacs()
{
    BLib::DIMACSCache* dimacs = new BLib::DIMACSCache();
    return (Bosph::DIMACS*)dimacs;
}

void Bosphorus::add_dimacs_cl(Bosph::DIMACS* dim, Lit* lits, uint32_t size)
{
    auto dimacs = (BLib::DIMACSCache*)dim;
    dimacs->addClause(lits, size);
}

Bosph::ANF* Bosphorus::chunk_dimacs(Bosph::DIMACS* dim)
{
    check_library_in_use();

    auto dimacs = (BLib::DIMACSCache*)dim;
    const vector<Clause>& orig_clauses(dimacs->getClauses());
    size_t orig_var = dimacs->getMaxVar();
    size_t maxVar = orig_var;

    if (dat->config.verbosity >= 1) {
        cout << "c [cnf-to-anf] Chopping up CNF with " << orig_var << " variables." << endl;
    }

    // Chunk up by L positive literals. L = config.cutNum
    vector<Clause> chunked_clauses;
    for (auto clause : orig_clauses) {
        // small already
        if (clause.size() <= dat->config.cutNum) {
            chunked_clauses.push_back(clause);
            continue;
        }

        // Count number of positive literals
        size_t positive_count = 0;
        for (const Lit& l : clause.getLits()) {
            positive_count += !l.sign();
        }
        if (positive_count <= dat->config.cutNum) {
            chunked_clauses.push_back(clause);
            continue;
        }

        // need to chop it up
        if (dat->config.verbosity >= 4) {
            cout << "c [cnf-to-anf] Must chop up clause: " << clause << endl;
        }

        vector<Lit> collect;
        size_t count = 0;
        for (auto l : clause.getLits()) {
            collect.push_back(l);
            count += !l.sign();
            if (count > dat->config.cutNum) {
                // Create new aux
                Lit aux = Lit(maxVar, false);
                maxVar++;

                // replace the last one when a negative auxilary
                Lit prev = collect.back();
                collect.back() = ~aux;

                dat->clauses_needed_for_anf_import.push_back(collect);
                chunked_clauses.push_back(collect);
                if (dat->config.verbosity >= 4)
                    cout << "c [cnf-to-anf] --> " << collect << endl;

                collect.clear();
                collect.push_back(aux);
                collect.push_back(prev);
                count = 2; // because both aux and prev are positives!
            }
        } //idx
        if (!collect.empty()) {
            dat->clauses_needed_for_anf_import.push_back(collect);
            chunked_clauses.push_back(collect);
            if (dat->config.verbosity >= 4) {
                cout << "c [cnf-to-anf] --> " << collect << endl;
            }
        }
        if (dat->config.verbosity >= 5)
            cout << endl;
    } //for

    // Construct ANF
    if (dat->config.verbosity >= 1) {
        cout << "c [anf-to-cnf] Constructing ANF from CNF. New vars: "
        << (maxVar-orig_var)
        << " Extra cls needed : " << dat->clauses_needed_for_anf_import.size()
        << " Chunked cls: " << chunked_clauses.size()
        << " Vars: " << maxVar
        << endl;
    }

    // ring size = maxVar, because CNF variables start from 1
    dat->pring = new BoolePolyRing(maxVar);
    auto anf = new BLib::ANF(dat->pring, dat->config);
    // without a projection line the CNF's own variables are the projection
    // set: --allsol enumerates the solutions over them. The auxiliary
    // variables of chopped-up clauses are not functions of them, so then
    // the set counts as given: the written ANF and CNF must say it.
    if (dimacs->projectionGiven()) {
        anf->set_proj_set(dimacs->getProjection());
    } else {
        anf->set_proj_set_all(orig_var);
    }
    anf->set_proj_set_given(dimacs->projectionGiven() || maxVar > orig_var);
    for (auto clause : chunked_clauses) {
        BoolePolynomial poly(1, *dat->pring);
        for (const Lit& l : clause.getLits()) {
            BoolePolynomial alsoAdd(*dat->pring);
            if (!l.sign()) {
                alsoAdd = poly;
            }
            assert(l.var() < maxVar);
            poly *= BooleVariable(l.var(), *dat->pring);
            poly += alsoAdd;
        }
        anf->addBoolePolynomial(poly);
        if (dat->config.verbosity >= 5) {
            cout << clause << " -> " << poly << endl;
        }
    }

    return (Bosph::ANF*)anf;
}

void Bosphorus::write_anf(const char* fname, const Bosph::ANF* anf)
{
    std::ofstream ofs;
    ofs.open(fname);
    if (!ofs) {
        std::cerr << "c Error opening file \"" << fname << "\" for writing\n";
        exit(-1);
    } else {
        ofs << "c Executed arguments: " << dat->config.executedArgs << endl;
        ofs << *((BLib::ANF*)anf) << endl;
    }
    ofs.close();
}

Bosph::CNF* Bosphorus::write_cnf(
    const char* input_cnf_fname,
    const char* output_cnf_fname,
    const Bosph::ANF* a)
{
    assert(output_cnf_fname != NULL);

    auto cnf = cnf_from_anf_and_cnf(input_cnf_fname, a);
    if (output_cnf_fname != NULL) {
        output_cnf(output_cnf_fname, dat, (BLib::ANF*)a, (BLib::CNF*)cnf, get_proj_set(a));
    }

    return (Bosph::CNF*)cnf;
}

Bosph::CNF* Bosphorus::write_cnf(
    const char* output_cnf_fname,
    const ::ANF* a)
{
    limit_library_threads(dat->config.numThreads);
    auto anf = (const BLib::ANF*)a;
    auto cnf = (BLib::CNF*)anf_to_cnf(a);
    if (output_cnf_fname != NULL) {
        output_cnf(output_cnf_fname, dat, anf, cnf, get_proj_set(a));
    }

    return (Bosph::CNF*)cnf;
}

void Bosphorus::write_solution_map(Bosph::CNF* c, std::ofstream* ofs)
{
    auto cnf = (BLib::CNF*)c;
    cnf->print_solution_map(ofs);
}

void Bosphorus::write_solution_map(Bosph::ANF* a, std::ofstream* ofs)
{
    auto anf = (BLib::ANF*)a;
    anf->print_solution_map(ofs);
}

void Bosphorus::get_solution_map(const Bosph::ANF* a, map<uint32_t, VarMap>& ret) const
{
    auto anf = (const BLib::ANF*)a;
    anf->get_solution_map(ret);
}


std::set<size_t> Bosphorus::get_proj_set(const Bosph::ANF* a) const
{
    auto anf = (const BLib::ANF*)a;
    return anf->get_proj_set();
}

void Bosphorus::get_solution_map(const Bosph::CNF* c, map<uint32_t, VarMap>& ret) const
{
    auto cnf = (const BLib::CNF*)c;
    cnf->get_solution_map(ret);
}

Bosph::CNF* Bosphorus::anf_to_cnf(const Bosph::ANF* a)
{
    auto anf = (BLib::ANF*)a;

    double convStartTime = cpuTime();
    auto cnf = new BLib::CNF(*anf, dat->config);
    if (dat->config.verbosity >= 2) {
        cout << "c [CNF conversion] in " << (cpuTime() - convStartTime)
             << " seconds.\n";
        cnf->printStats();
    }
    return (Bosph::CNF*)cnf;
}

//NOTE: cnf_filename is only needed in case SAT-based simplification
//      is used. NULL is also acceptable here.
Bosph::CNF* Bosphorus::cnf_from_anf_and_cnf(const char* cnf_fname, const ANF* a)
{
    auto anf = (BLib::ANF*)a;
    double convStartTime = cpuTime();

    //Add init, trivial, and clauses_needed_for_anf_import to CNF + original CNF
    auto cnf = new BLib::CNF(cnf_fname, *anf, dat->clauses_needed_for_anf_import, dat->config);

    if (dat->config.verbosity >= 2) {
        cout << "c [CNF enhancing] in " << (cpuTime() - convStartTime)
             << " seconds.\n";
        cnf->printStats();
    }
    return (Bosph::CNF*)cnf;
}

uint32_t Bosphorus::get_max_var(const Bosph::CNF* c) const
{
    auto cnf = (const BLib::CNF*)c;
    return cnf->getNumVars();
}

const char* Bosphorus::get_var_name(const ANF* a, uint32_t var) const
{
    auto anf = (const BLib::ANF*)a;
    return anf->getRing().getVariableName(var);
}

uint32_t Bosphorus::get_max_var(const ANF* a) const
{
    auto anf = (const BLib::ANF*)a;
    return anf->getNumVars();
}

bool Bosphorus::simplify(ANF* a, const char* orig_cnf_file, uint32_t max_iters)
{
    auto anf = (BLib::ANF*)a;
    limit_library_threads(dat->config.numThreads);

    cout << "c [boshp] Running iterative simplification..." << endl;
    bool timeout = (cpuTime() > dat->config.maxTime);
    if (timeout) {
        if (dat->config.verbosity) {
            cout << "c Timeout before learning" << endl;
        }
        return anf->getOK();
    }

    double loopStartTime = cpuTime();
    // Perform initial propagation to avoid needing >= 2 iterations
    if (!anf->propagate()) {
        cout << "c ANF is UNSAT after propagation" << endl;
        return false;
    }
    timeout = (cpuTime() > dat->config.maxTime);

    // Strategies, in the order they run within one iteration. The in-place
    // rewrite rules are cheap so they go first; XL/ElimLin/SAT learn facts
    // on a copy of the system.
    enum { S_REWRITE = 0, S_XL, S_EL, S_SAT, S_NUM };
    static const char* strategy_str[] = {"Rewrite", "XL", "ElimLin", "SAT"};
    static const char* rule_str[] = {"rewrite", "xl", "elimlin", "sat-simp"};
    const int* const enabled[] = {&dat->config.doRewrite, &dat->config.doXL,
                                  &dat->config.doEL, &dat->config.doSAT};

    bool changes[S_NUM]; // any changes for the strategies
    size_t waits[S_NUM];
    size_t countdowns[S_NUM];
    unsigned zero_streak[S_NUM]; // consecutive runs that learnt nothing
    bool retired[S_NUM];         // learnt nothing twice in a row: not run again
    // the system's stats after a run that learnt nothing: running the same
    // strategy again on an unchanged system cannot learn anything either
    BLib::ANFStats zero_stats[S_NUM];
    bool zero_stats_valid[S_NUM];
    auto same_stats = [](const BLib::ANFStats& a, const BLib::ANFStats& b) {
        return a.eqs == b.eqs && a.monoms == b.monoms && a.lin_eqs == b.lin_eqs &&
               a.nonlin_eqs == b.nonlin_eqs && a.set_vars == b.set_vars &&
               a.repl_vars == b.repl_vars && a.free_vars == b.free_vars;
    };
    for (unsigned i = 0; i < S_NUM; i++) {
        zero_stats_valid[i] = false;
        changes[i] = true;
        waits[i] = 0;
        countdowns[i] = 0;
        zero_streak[i] = 0;
        retired[i] = false;
    }
    // XL and ElimLin work on a copy of the system: leave out the equations
    // with thousands of terms (products of long linear factors), they only
    // make the Macaulay matrix huge
    auto short_eqs = [&]() {
        vector<BoolePolynomial> out;
        for (size_t i = 0; i < anf->size(); i++) {
            if (anf->getEqLen(i) <= dat->config.xlMaxLen) out.push_back(anf->eq(i));
        }
        return out;
    };
    uint32_t iters = 0;
    unsigned subiter = 0;
    BLib::CNF* cnf = NULL;
    BLib::SimplifyBySat* sbs = NULL;

    auto any_changes = [&]() {
        for (unsigned i = 0; i < S_NUM; i++) if (changes[i]) return true;
        return false;
    };

    while (
        !timeout
        && anf->getOK()
        && iters < max_iters
        && (any_changes() || iters < 3)
    ) {
        cout << "c [iter-simp] ------ Iteration " << std::fixed << std::dec
             << (int)iters << endl;

        const double startTime = cpuTime();
        int num_learnt = 0;
        bool needs_propagate = true;

        // Prints the ANF stats before the strategy runs and, when it goes
        // out of scope at the end of this iteration, after it (and after
        // the propagation of what it learnt). The rewrite rules print their
        // own per-rule stats so they get no outer scope.
        std::unique_ptr<BLib::SimpStatsScope> stats_scope;
        if (countdowns[subiter] == 0 && *enabled[subiter] && subiter != S_REWRITE && !retired[subiter]) {
            stats_scope.reset(new BLib::SimpStatsScope(*anf, rule_str[subiter]));
        }

        if (!retired[subiter] && countdowns[subiter] == 0 && subiter != S_REWRITE &&
            *enabled[subiter] && zero_stats_valid[subiter] &&
            same_stats(zero_stats[subiter], anf->get_stats())) {
            retired[subiter] = true;
            stats_scope.reset();
            if (dat->config.verbosity >= 1) {
                cout << "c [" << strategy_str[subiter]
                     << "] learnt nothing and the system has not changed since, not running it again" << endl;
            }
        }
        if (retired[subiter]) {
            // nothing to do
        } else if (countdowns[subiter] > 0) {
            cout << "c [" << strategy_str[subiter] << "] waiting for "
                 << countdowns[subiter] << " iteration(s)." << endl;
        } else {
            const size_t prevsz = dat->learnt.size();
            bool sub_iter_performed = false;
            switch (subiter) {
                case S_REWRITE:
                    if (dat->config.doRewrite) {
                        sub_iter_performed = true;
                        needs_propagate = false; // the rules propagate themselves
                        // progress means a smaller system or more variables
                        // known, not the number of rewrites: rewriting the
                        // same equations back and forth is no progress
                        const BLib::ANFStats bef = anf->get_stats();
                        anf->rewrite_inplace();
                        const BLib::ANFStats aft = anf->get_stats();
                        num_learnt = (aft.monoms < bef.monoms || aft.eqs < bef.eqs ||
                                      aft.set_vars + aft.repl_vars > bef.set_vars + bef.repl_vars) ? 1 : 0;
                    }
                    break;
                case S_XL:
                    if (dat->config.doXL) {
                        sub_iter_performed = true;
                        const vector<BoolePolynomial> eqs_for_xl = short_eqs();
                        if (!extendedLinearization(dat->config, eqs_for_xl,
                                                   dat->learnt)) {
                            anf->setNOTOK();
                        } else {
                            vector<BoolePolynomial> fresh;
                            for (size_t i = prevsz; i < dat->learnt.size(); ++i) {
                                if (!dat->is_new_fact(dat->learnt[i])) continue;
                                fresh.push_back(dat->learnt[i]);
                                if (dat->config.verbosity > 4)  {
                                    cout << "Xl Learnt poly: " << dat->learnt[i] << endl;
                                }
                            }
                            num_learnt += anf->add_linearly_new_facts(fresh, false);
                        }
                    }
                    break;
                case S_EL:
                    if (dat->config.doEL) {
                        sub_iter_performed = true;
                        const vector<BoolePolynomial> eqs_for_el = short_eqs();
                        if (!elimLin(dat->config, eqs_for_el, dat->learnt)) {
                            anf->setNOTOK();
                        } else {
                            vector<BoolePolynomial> fresh;
                            for (size_t i = prevsz; i < dat->learnt.size(); ++i) {
                                if (!dat->is_new_fact(dat->learnt[i])) continue;
                                fresh.push_back(dat->learnt[i]);
                                if (dat->config.verbosity > 4)  {
                                    cout << "EL Learnt poly: " << dat->learnt[i] << endl;
                                }
                            }
                            num_learnt += anf->add_linearly_new_facts(fresh, false);
                        }
                    }
                    break;
                case S_SAT:
                    if (dat->config.doSAT) {
                        sub_iter_performed = true;
                        size_t no_cls = 0;
                        if (orig_cnf_file) {
                            if (cnf == NULL) {
                                assert(sbs == NULL);
                                cnf = new BLib::CNF(orig_cnf_file, *anf,
                                              dat->clauses_needed_for_anf_import, dat->sat_config);
                                sbs = new BLib::SimplifyBySat(*cnf, dat->sat_config);
                            } else {
                                no_cls = cnf->update();
                            }
                        } else {
                            delete cnf;
                            delete sbs;
                            cnf = new BLib::CNF(*anf, dat->sat_config);
                            sbs = new BLib::SimplifyBySat(*cnf, dat->sat_config);
                        }

                        lbool ret = sbs->simplify(dat->config.numConfl_lim,
                                      dat->config.numConfl_inc, dat->config.maxTime,
                                      no_cls, dat->learnt, *anf);

                        if (ret != l_False) {
                            vector<BoolePolynomial> fresh;
                            for (size_t i = prevsz; i < dat->learnt.size(); ++i) {
                                if (!dat->is_new_fact(dat->learnt[i])) continue;
                                fresh.push_back(dat->learnt[i]);
                                if (dat->config.verbosity > 4)  {
                                    cout << "SAT Learnt poly: " << dat->learnt[i] << endl;
                                }
                            }
                            num_learnt += anf->add_linearly_new_facts(fresh, true);
                        }
                    }
                    break;
            }

            if (dat->config.verbosity >= 2 && sub_iter_performed) {
                cout << "c [" << strategy_str[subiter] << "] learnt "
                     << num_learnt << " new facts in "
                     << (cpuTime() - startTime) << " seconds." << endl;
            }
            if (sub_iter_performed && subiter != S_REWRITE) {
                if (num_learnt == 0) {
                    zero_stats[subiter] = anf->get_stats();
                    zero_stats_valid[subiter] = true;
                }
                zero_streak[subiter] = (num_learnt > 0) ? 0 : zero_streak[subiter] + 1;
                if (zero_streak[subiter] >= 2) {
                    retired[subiter] = true;
                    if (dat->config.verbosity >= 1) {
                        cout << "c [" << strategy_str[subiter]
                             << "] learnt nothing twice in a row, not running it again" << endl;
                    }
                }
            }
        }

        // Check if there are any changes to the system
        if (num_learnt <= 0) {
            changes[subiter] = false;
        } else {
            changes[subiter] = true;
            bool ok = needs_propagate ? anf->propagate() : anf->getOK();
            if (!ok) {
                if (dat->config.verbosity >= 1) {
                    cout << "c [ANF Propagation] is false\n";
                }
                anf->setNOTOK();
            }
        }

        // Scheduling strategies
        if (changes[subiter]) {
            waits[subiter] = 0;
        } else {
            if (countdowns[subiter] > 0)
                --countdowns[subiter];
            else {
                static size_t series[] = {0, 1,  1,  2,  3,  5,
                                          8, 13, 21, 34, 55, 89};
                countdowns[subiter] = series[std::min(
                    waits[subiter], sizeof(series) / sizeof(series[0]) - 1)];
                ++waits[subiter];
            }
        }

        //Schedule next iteration
        if (subiter < S_NUM - 1) {
            ++subiter;
        } else {
            ++iters;
            subiter = 0;
            deduplicate(); // because this is a good time to do this
        }
        timeout = (cpuTime() > dat->config.maxTime);
    }

    if (dat->config.verbosity) {
        cout << "c [";
        if (timeout) {
            cout << "Timeout";
        }

        cout << " after " << iters << '.' << subiter
             << " iteration(s) in " << (cpuTime() - loopStartTime)
             << " seconds.]\n";
    }

    delete sbs;
    delete cnf;
    anf->contextualize(dat->learnt);
    return anf->getOK();
}

void Bosphorus::deduplicate()
{
    vector<BoolePolynomial> dedup;
    BLib::ANF::eqs_hash_t hash;
    for (const BoolePolynomial& p : dat->learnt) {
        if (hash.insert(p.hash()).second)
            dedup.push_back(p);
    }
    if (dat->config.verbosity >= 3) {
        cout << "c [Dedup] " << dat->learnt.size() << "->" << dedup.size() << endl;
    }
    dat->learnt.swap(dedup);
}

void Bosphorus::add_trivial_learnt_from_anf_to_learnt(ANF* a, ANF* o)
{
    auto anf = (BLib::ANF*)a;
    auto other = (BLib::ANF*)o;

    const BLib::ANF::eqs_hash_t& orig_eqs_hash = other->getEqsHash();

    // Add *NEW* assignments and equivalences
    for (uint32_t v = 0; v < anf->getRing().nVariables(); v++) {
        const lbool val = anf->value(v);
        const Lit lit = anf->getReplaced(v);
        BooleVariable bv = anf->getRing().variable(v);
        if (val != l_Undef) {
            BoolePolynomial assignment(bv + BooleConstant(val == l_True));
            if (orig_eqs_hash.find(assignment.hash()) == orig_eqs_hash.end())
                dat->learnt.push_back(assignment);
        } else if (lit != Lit(v, false)) {
            BooleVariable bv2 = anf->getRing().variable(lit.var());
            BoolePolynomial equivalence(bv + bv2 + BooleConstant(lit.sign()));
            if (orig_eqs_hash.find(equivalence.hash()) == orig_eqs_hash.end())
                dat->learnt.push_back(equivalence);
        }
    }
}

vector<Clause> Bosphorus::get_learnt(ANF* a)
{
    auto anf = (BLib::ANF*)a;

    vector<vector<int>> ret;
    auto anf2 = new BLib::ANF(&anf->getRing(), dat->config);
    for(const auto& l: dat->learnt) {
        anf2->addBoolePolynomial(l);
    }
    auto cnf = new BLib::CNF(*anf2, dat->config);
    return cnf->get_clauses_simple();
}

vector<std::pair<vector<uint32_t>, bool> > Bosphorus::get_xor_clauses(CNF* c)
{
    auto cnf = (BLib::CNF*)c;
    return cnf->getXorClauses();
}

vector<Clause> Bosphorus::get_clauses(CNF* c)
{
    auto cnf = (BLib::CNF*)c;
    vector<Clause> ret;
    for(const auto& cls: cnf->getClauses()) {
        for(const auto&c : cls.first) {
            ret.push_back(c);
        }
    }
    return ret;
}

void Bosphorus::set_config(void* cfg)
{
    dat->config = *(BLib::ConfigData*)cfg;
    limit_library_threads(dat->config.numThreads);
    dat->sat_config = dat->config;
    dat->sat_config.doPartner = false;
    dat->sat_config.xorClauses = true;
}

const char* Bosphorus::get_compilation_env()
{
    return ::BLib::get_compilation_env();

}

const char* Bosphorus::get_version_tag()
{
    return ::BLib::get_version_tag();
}

const char* Bosphorus::get_version_sha1()
{
    return ::BLib::get_version_sha1();
}

bool Bosphorus::evaluate(const Bosph::ANF* a, const vector<lbool>& sol)
{
    auto anf = (const BLib::ANF*)a;
    return anf->evaluate(sol);
}


void Bosphorus::print_stats(Bosph::ANF* a)
{
    auto anf = (BLib::ANF*)a;
    anf->printStats();
}

Bosph::ANF* Bosphorus::copy_anf_no_replacer(Bosph::ANF* a)
{
    auto anf = (BLib::ANF*)a;
    auto orig_anf = new BLib::ANF(*anf, BLib::anf_no_replacer_tag());
    return (Bosph::ANF*)orig_anf;
}

void Bosphorus::print_anf(Bosph::ANF* a)
{
    auto anf = (BLib::ANF*)a;
    cout << *anf << endl;
}

size_t Bosphorus::get_learnt_size() const
{
    return dat->learnt.size();
}


void Bosphorus::delete_anf(Bosph::ANF* a)
{
    auto anf = (BLib::ANF*)a;
    delete anf;
}

void Bosphorus::delete_dimacs(Bosph::DIMACS* d)
{
    auto dimacs = (BLib::DIMACSCache*)d;
    delete dimacs;
}
